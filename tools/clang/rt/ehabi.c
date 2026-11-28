/* Copied unchanged from the owner's ~/work/symbian-clang/open-sdk/runtime/ehabi.c (clean-room EHABI personality,
 * proven on a real N95), with qembian fixes marked `qembian:` (UCB layout, r12 = UCB, TARGET2 type entries,
 * the personalities' phase logic after GCC's ARM personality; tests/clang_ehabi_test.py). Built into tools/clang/symbian-clang.sh sc_rt for apps compiled with exceptions. */
/*
 * ARM EHABI Exception Handling Support — clean-room implementation
 *
 * Based on:
 *   - ARM EHABI specification (IHI0038B), sections 7-9
 *   - Itanium C++ ABI Exception Handling (for LSDA format)
 *
 * Replaces GCC's eh_personality.o, pr-support.o, unwind-c.o
 *
 * All low-level unwinder functions (_Unwind_VRS_*, __aeabi_unwind_cpp_pr*)
 * and C++ exception runtime (__cxa_*) are imported from drtaeabi.dll.
 * This file provides the "glue" layer: bytecode interpreter, LSDA parser,
 * and personality routines.
 */

typedef unsigned int uint32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;
typedef int int32_t;
typedef short int16_t;

/* ===== ARM EHABI constants ===== */

/* _Unwind_State */
#define _US_VIRTUAL_UNWIND_FRAME  0
#define _US_UNWIND_FRAME_STARTING 1
#define _US_UNWIND_FRAME_RESUME   2
#define _US_ACTION_MASK           3
#define _US_FORCE_UNWIND          8

/* _Unwind_Reason_Code */
#define _URC_OK                0
#define _URC_HANDLER_FOUND     6
#define _URC_INSTALL_CONTEXT   7
#define _URC_CONTINUE_UNWIND   8
#define _URC_FAILURE           9

/* VRS register classes and representations */
#define _UVRSC_CORE   0
#define _UVRSC_VFP    1
#define _UVRSD_UINT32 0
#define _UVRSD_VFPX   1
#define _UVRSD_DOUBLE  3

/* DWARF encoding constants */
#define DW_EH_PE_absptr  0x00
#define DW_EH_PE_uleb128 0x01
#define DW_EH_PE_udata2  0x02
#define DW_EH_PE_udata4  0x03
#define DW_EH_PE_sleb128 0x09
#define DW_EH_PE_sdata2  0x0a
#define DW_EH_PE_sdata4  0x0b
#define DW_EH_PE_pcrel   0x10
#define DW_EH_PE_indirect 0x80
#define DW_EH_PE_omit    0xff

/* ===== ARM EHABI UCB structure (IHI0038B section 7.2) ===== */

typedef struct _Unwind_Control_Block {
    char exception_class[8];                    /* 0x00 */
    void (*exception_cleanup)(int, struct _Unwind_Control_Block *); /* 0x08 */
    struct {
        uint32_t reserved1;                     /* 0x0C */
        uint32_t ehtp;                          /* 0x10 */
        uint32_t additional;                    /* 0x14 */
        uint32_t reserved2;                     /* 0x18 */
        uint32_t reserved3;                     /* 0x1C */
    } unwinder_cache;
    struct {
        uint32_t sp;                            /* 0x20 */
        uint32_t bitpattern[5];                 /* 0x24; qembian: [5] as in the EHABI (was [4]: pr_cache 4 low) */
    } barrier_cache;
    struct {
        uint32_t bitpattern[4];                 /* 0x38 */
    } cleanup_cache;
    struct {
        uint32_t fnstart;                       /* 0x48 */
        uint32_t ehtp;                          /* 0x4C */
    } pr_cache;
} _Unwind_Control_Block;

typedef void _Unwind_Context;

/* ===== Imports from drtaeabi.dll ===== */

extern int _Unwind_VRS_Get(_Unwind_Context *, int, uint32_t, int, void *);
extern int _Unwind_VRS_Set(_Unwind_Context *, int, uint32_t, int, void *);
extern int _Unwind_VRS_Pop(_Unwind_Context *, int, uint32_t, int);

extern void *__cxa_begin_catch(_Unwind_Control_Block *);
extern void __cxa_begin_cleanup(_Unwind_Control_Block *);
extern void __cxa_call_terminate(_Unwind_Control_Block *);
extern int __cxa_type_match(_Unwind_Control_Block *, const void *, int, void **);

extern void abort(void);
extern void _ZSt9terminatev(void);
extern void _ZSt10unexpectedv(void);

/* ===== VRS helpers ===== */

static uint32_t vrs_get(_Unwind_Context *ctx, uint32_t reg)
{
    uint32_t val;
    _Unwind_VRS_Get(ctx, _UVRSC_CORE, reg, _UVRSD_UINT32, &val);
    return val;
}

static void vrs_set(_Unwind_Context *ctx, uint32_t reg, uint32_t val)
{
    _Unwind_VRS_Set(ctx, _UVRSC_CORE, reg, _UVRSD_UINT32, &val);
}

/* ===== Unwind bytecode state ===== */

typedef struct {
    uint32_t data;
    uint32_t *next;
    uint8_t bytes_left;
    uint8_t words_left;
} unwind_state;

static uint8_t next_byte(unwind_state *s)
{
    uint8_t b;
    if (s->bytes_left == 0) {
        if (s->words_left == 0)
            return 0xb0; /* FINISH */
        s->data = *(s->next++);
        s->words_left--;
        s->bytes_left = 3;
    } else {
        s->bytes_left--;
    }
    b = (uint8_t)(s->data >> 24);
    s->data <<= 8;
    return b;
}

/* ===== __gnu_unwind_execute ===== */
/* ARM EHABI section 9.3 — unwind instruction interpreter */

int __gnu_unwind_execute(_Unwind_Context *ctx, unwind_state *s)
{
    int set_pc = 0;

    for (;;) {
        uint8_t op = next_byte(s);

        if ((op & 0xc0) == 0x00) {
            /* 00xxxxxx: vsp += (xxxxxx << 2) + 4 */
            uint32_t vsp = vrs_get(ctx, 13);
            vsp += ((uint32_t)(op & 0x3f) << 2) + 4;
            vrs_set(ctx, 13, vsp);
        }
        else if ((op & 0xc0) == 0x40) {
            /* 01xxxxxx: vsp -= (xxxxxx << 2) + 4 */
            uint32_t vsp = vrs_get(ctx, 13);
            vsp -= ((uint32_t)(op & 0x3f) << 2) + 4;
            vrs_set(ctx, 13, vsp);
        }
        else if ((op & 0xf0) == 0x80) {
            /* 1000iiii iiiiiiii: pop r4-r15 under mask */
            uint8_t op2 = next_byte(s);
            uint32_t mask = ((uint32_t)(op & 0x0f) << 8) | op2;
            if (mask == 0)
                return _URC_FAILURE; /* Refuse to unwind */
            /* bits 0-7 = r4-r11, bit 8 = r14, bits 9-11 = r12,r13,r15 */
            uint32_t regmask = (mask & 0xff) << 4;
            if (mask & 0x100) regmask |= (1u << 14);
            if (mask & 0x200) regmask |= (1u << 15);
            if (regmask & (1u << 15)) set_pc = 1;
            _Unwind_VRS_Pop(ctx, _UVRSC_CORE, regmask, _UVRSD_UINT32);
        }
        else if ((op & 0xf0) == 0x90) {
            /* 10010rrr: vsp = r[rrr] */
            uint32_t reg = op & 0x07;
            if (reg == 13 || reg == 15)
                return _URC_FAILURE;
            vrs_set(ctx, 13, vrs_get(ctx, reg));
        }
        else if ((op & 0xf8) == 0xa0) {
            /* 10100nnn: pop r4-r[4+nnn] */
            uint32_t regmask = 0;
            uint32_t i;
            for (i = 4; i <= 4 + (op & 0x07); i++)
                regmask |= (1u << i);
            _Unwind_VRS_Pop(ctx, _UVRSC_CORE, regmask, _UVRSD_UINT32);
        }
        else if ((op & 0xf8) == 0xa8) {
            /* 10101nnn: pop r4-r[4+nnn], r14 */
            uint32_t regmask = (1u << 14);
            uint32_t i;
            for (i = 4; i <= 4 + (op & 0x07); i++)
                regmask |= (1u << i);
            _Unwind_VRS_Pop(ctx, _UVRSC_CORE, regmask, _UVRSD_UINT32);
        }
        else if (op == 0xb0) {
            /* 10110000: Finish */
            if (!set_pc)
                vrs_set(ctx, 15, vrs_get(ctx, 14));
            return _URC_OK;
        }
        else if (op == 0xb1) {
            /* 10110001 0000iiii: pop r0-r3 under mask */
            uint8_t mask = next_byte(s);
            if (mask == 0 || (mask & 0xf0))
                return _URC_FAILURE;
            _Unwind_VRS_Pop(ctx, _UVRSC_CORE, (uint32_t)mask, _UVRSD_UINT32);
        }
        else if (op == 0xb2) {
            /* 10110010 uleb128: vsp += 0x204 + (uleb128 << 2) */
            uint32_t vsp = vrs_get(ctx, 13);
            uint32_t offset = 0;
            int shift = 0;
            uint8_t byte;
            do {
                byte = next_byte(s);
                offset |= (uint32_t)(byte & 0x7f) << shift;
                shift += 7;
            } while (byte & 0x80);
            vsp += 0x204 + (offset << 2);
            vrs_set(ctx, 13, vsp);
        }
        else if (op == 0xb3) {
            /* 10110011 sssscccc: pop VFP D[s]-D[s+c] (FSTMX) */
            uint8_t op2 = next_byte(s);
            uint32_t disc = ((uint32_t)(op2 >> 4) << 16) | ((op2 & 0x0f) + 1);
            _Unwind_VRS_Pop(ctx, _UVRSC_VFP, disc, _UVRSD_VFPX);
        }
        else if ((op & 0xf8) == 0xc0) {
            uint32_t nnn = op & 0x07;
            if (nnn == 6) {
                /* 11000110 sssscccc: pop VFP VPUSH */
                uint8_t op2 = next_byte(s);
                uint32_t disc = ((uint32_t)(op2 >> 4) << 16) | ((op2 & 0x0f) + 1);
                _Unwind_VRS_Pop(ctx, _UVRSC_VFP, disc, _UVRSD_DOUBLE);
            } else if (nnn == 7) {
                /* 11000111 mask: pop VFP D0-D3 */
                uint8_t mask = next_byte(s);
                if (mask == 0 || (mask & 0xf0))
                    return _URC_FAILURE;
                _Unwind_VRS_Pop(ctx, _UVRSC_VFP, (uint32_t)mask, _UVRSD_DOUBLE);
            } else {
                /* 11000nnn: pop VFP D8-D[8+nnn] (FSTMX) */
                uint32_t disc = (8u << 16) | (nnn + 1);
                _Unwind_VRS_Pop(ctx, _UVRSC_VFP, disc, _UVRSD_VFPX);
            }
        }
        else if ((op & 0xf8) == 0xc8) {
            /* 11001000/11001001 sssscccc: pop VFP VPUSH */
            uint8_t op2 = next_byte(s);
            uint32_t start = (op2 >> 4) & 0x0f;
            if (op == 0xc8) start += 16;
            uint32_t disc = (start << 16) | ((op2 & 0x0f) + 1);
            _Unwind_VRS_Pop(ctx, _UVRSC_VFP, disc, _UVRSD_DOUBLE);
        }
        else if ((op & 0xf8) == 0xd0) {
            /* 11010nnn: pop VFP D8-D[8+nnn] (VPUSH) */
            uint32_t disc = (8u << 16) | ((op & 0x07) + 1);
            _Unwind_VRS_Pop(ctx, _UVRSC_VFP, disc, _UVRSD_DOUBLE);
        }
        else {
            return _URC_FAILURE;
        }
    }
}

/* ===== __gnu_unwind_frame ===== */
/* Sets up bytecode state from UCB's pr_cache and calls the interpreter.
 * pr_cache.ehtp points to the EHT entry (generic format):
 *   word 0: prel31 offset to personality routine
 *   word 1: [N(8)][instruction bytes(24)]  — N additional words follow
 *   words 2..1+N: more instruction bytes
 *   LSDA follows
 */

int __gnu_unwind_frame(_Unwind_Control_Block *ucb, _Unwind_Context *ctx)
{
    uint32_t *ptr = (uint32_t *)ucb->pr_cache.ehtp;
    ptr++; /* skip personality routine prel31 pointer */

    unwind_state s;
    s.data = (*ptr) << 8;          /* skip N byte, shift instructions up */
    s.bytes_left = 3;              /* qembian: 3 opcode bytes follow N in this word (was 2: the third was lost) */
    s.next = ptr + 1;
    s.words_left = (*ptr >> 24);   /* N additional words */

    return __gnu_unwind_execute(ctx, &s);
}

/* ===== LSDA parsing helpers ===== */

static uint32_t read_uleb128(const uint8_t **p)
{
    uint32_t result = 0;
    int shift = 0;
    uint8_t byte;
    do {
        byte = *(*p)++;
        result |= (uint32_t)(byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    return result;
}

static int32_t read_sleb128(const uint8_t **p)
{
    int32_t result = 0;
    int shift = 0;
    uint8_t byte;
    do {
        byte = *(*p)++;
        result |= (int32_t)(byte & 0x7f) << shift;
        shift += 7;
    } while (byte & 0x80);
    if (shift < 32 && (byte & 0x40))
        result |= -(1 << shift);
    return result;
}

/* Read an encoded pointer value per DWARF encoding byte */
static uint32_t read_encoded(const uint8_t **p, uint8_t enc)
{
    const uint8_t *start = *p;
    uint32_t val;

    if (enc == DW_EH_PE_omit) return 0;

    switch (enc & 0x0f) {
    case DW_EH_PE_absptr:
    case DW_EH_PE_udata4:
    case DW_EH_PE_sdata4:
        val = *(const uint32_t *)*p;
        *p += 4;
        break;
    case DW_EH_PE_udata2:
        val = *(const uint16_t *)*p;
        *p += 2;
        break;
    case DW_EH_PE_sdata2:
        val = (uint32_t)(int32_t)*(const int16_t *)*p;
        *p += 2;
        break;
    case DW_EH_PE_uleb128:
        val = read_uleb128(p);
        break;
    case DW_EH_PE_sleb128:
        val = (uint32_t)read_sleb128(p);
        break;
    default:
        abort();
        return 0;
    }

    if (val == 0) return 0; /* null stays null regardless of adjustments */

    switch (enc & 0x70) {
    case 0x00: break;                          /* absptr */
    case DW_EH_PE_pcrel: val += (uint32_t)start; break;
    default: break;
    }

    if (enc & DW_EH_PE_indirect)
        val = *(uint32_t *)val;

    return val;
}

/* Size of one encoded value */
static int encoded_size(uint8_t enc)
{
    switch (enc & 0x0f) {
    case DW_EH_PE_absptr:
    case DW_EH_PE_udata4:
    case DW_EH_PE_sdata4: return 4;
    case DW_EH_PE_udata2:
    case DW_EH_PE_sdata2: return 2;
    default: return 4;
    }
}

/* ===== Accessor functions ===== */
/* The unwinder stores UCB pointer in r12 of VRS before calling personality */

uint32_t _Unwind_GetLanguageSpecificData(_Unwind_Context *ctx)
{
    _Unwind_Control_Block *ucb = (_Unwind_Control_Block *)vrs_get(ctx, 12);
    uint32_t *ptr = (uint32_t *)ucb->pr_cache.ehtp;
    ptr++; /* skip personality prel31 */
    uint32_t n = (*ptr >> 24) & 0xff;
    return (uint32_t)(ptr + 1 + n); /* LSDA follows unwind instructions */
}

uint32_t _Unwind_GetRegionStart(_Unwind_Context *ctx)
{
    _Unwind_Control_Block *ucb = (_Unwind_Control_Block *)vrs_get(ctx, 12);
    return ucb->pr_cache.fnstart;
}

uint32_t _Unwind_GetDataRelBase(_Unwind_Context *ctx)
{
    (void)ctx;
    return 0;
}

uint32_t _Unwind_GetTextRelBase(_Unwind_Context *ctx)
{
    (void)ctx;
    return 0;
}

/* ===== LSDA scanning ===== */

typedef struct {
    uint32_t lpstart;
    const uint8_t *ttype_base;
    uint8_t ttype_enc;
    uint8_t cs_enc;
    const uint8_t *cs_table;
    const uint8_t *cs_table_end;
    const uint8_t *action_table;
} lsda_info;

static void parse_lsda_header(const uint8_t *lsda, uint32_t region_start, lsda_info *info)
{
    const uint8_t *p = lsda;

    /* LPStart */
    uint8_t lpstart_enc = *p++;
    if (lpstart_enc == DW_EH_PE_omit)
        info->lpstart = region_start;
    else
        info->lpstart = read_encoded(&p, lpstart_enc);

    /* TType */
    info->ttype_enc = *p++;
    if (info->ttype_enc != DW_EH_PE_omit) {
        uint32_t ttype_off = read_uleb128(&p);
        info->ttype_base = p + ttype_off;
    } else {
        info->ttype_base = 0;
    }

    /* Call site table */
    info->cs_enc = *p++;
    uint32_t cs_len = read_uleb128(&p);
    info->cs_table = p;
    info->cs_table_end = p + cs_len;
    info->action_table = p + cs_len;
}

/* Get type_info pointer from TType table for a given type_filter index */
static uint32_t get_ttype_entry(const lsda_info *info, int32_t type_filter)
{
    if (!info->ttype_base || type_filter <= 0)
        return 0;
    int sz = encoded_size(info->ttype_enc);
    const uint8_t *entry = info->ttype_base - type_filter * sz;
    /* qembian: clang writes these entries as R_ARM_TARGET2 under an absptr encoding byte; what they hold is
     * the platform's TARGET2, as GCC's _Unwind_decode_typeinfo_ptr knows. Ours is ld.lld's default, GOT_PREL:
     * entry + offset = a GOT slot (in the code segment, relocated or import-fixed up) holding the type_info. */
    if (info->ttype_enc == 0x00 /* DW_EH_PE_absptr */) {
        int32_t off = *(const int32_t *)entry;
        if (!off)
            return 0;
        return *(const uint32_t *)(entry + off);
    }
    return read_encoded(&entry, info->ttype_enc);
}

/* Scan call site table, find landing pad and action for given IP */
static int find_call_site(const lsda_info *info, uint32_t ip,
                          uint32_t *out_lp, int32_t *out_action)
{
    const uint8_t *p = info->cs_table;
    while (p < info->cs_table_end) {
        uint32_t cs_start = read_encoded(&p, info->cs_enc);
        uint32_t cs_len   = read_encoded(&p, info->cs_enc);
        uint32_t cs_lp    = read_encoded(&p, info->cs_enc);
        uint32_t cs_act   = read_uleb128(&p);

        if (ip >= cs_start && ip < cs_start + cs_len) {
            *out_lp = cs_lp ? info->lpstart + cs_lp : 0;
            *out_action = (int32_t)cs_act;
            return 1;
        }
    }
    return 0;
}

/* Check action table for a matching catch handler */
static int find_handler(const lsda_info *info, int32_t action_index,
                        _Unwind_Control_Block *ucb,
                        int32_t *out_filter, void **out_matched)
{
    if (action_index == 0)
        return 0; /* cleanup only */

    const uint8_t *p = info->action_table + action_index - 1;

    for (;;) {
        const uint8_t *filter_start = p;
        int32_t type_filter = read_sleb128(&p);
        const uint8_t *disp_pos = p;
        int32_t disp = read_sleb128(&p);

        if (type_filter > 0) {
            /* Catch clause */
            uint32_t type_info = get_ttype_entry(info, type_filter);
            if (type_info == 0) {
                /* catch(...) — matches everything */
                *out_filter = type_filter;
                *out_matched = 0;
                return 1;
            }
            void *matched = 0;
            if (__cxa_type_match(ucb, (const void *)type_info, 0, &matched)) {
                *out_filter = type_filter;
                *out_matched = matched;
                return 1;
            }
        } else if (type_filter < 0) {
            /* Exception specification — not used on Symbian */
        }
        /* type_filter == 0 is cleanup — not a handler */

        if (disp == 0) break;
        p = disp_pos + disp;
    }
    return 0;
}

/* ===== __gxx_personality_v0 ===== */
/* C++ personality routine for ARM EHABI
 * Called by the unwinder during exception propagation.
 *
 * Phase 1 (search): _US_VIRTUAL_UNWIND_FRAME — find a matching handler
 * Phase 2 (cleanup): _US_UNWIND_FRAME_STARTING — install handler or cleanup
 * Phase 2 (resume): _US_UNWIND_FRAME_RESUME — continue after cleanup
 *
 * On ARM EHABI, the personality routine calls __cxa_begin_catch/__cxa_begin_cleanup
 * BEFORE returning _URC_INSTALL_CONTEXT (unlike Itanium ABI).
 */

int __gxx_personality_v0(int state, _Unwind_Control_Block *ucb, _Unwind_Context *ctx)
{
    /* qembian: r12 = the UCB, as GCC's personality does (_Unwind_SetGR(context, 12, ucbp)): the accessors
     * below read it there, and the phone's unwinder (drtaeabi.dll, RVCT's) does not set it (null -> fault) */
    vrs_set(ctx, 12, (uint32_t)ucb);
    int phase = state & _US_ACTION_MASK;
    int forced = state & _US_FORCE_UNWIND;

    const uint8_t *lsda = (const uint8_t *)_Unwind_GetLanguageSpecificData(ctx);
    uint32_t region_start = _Unwind_GetRegionStart(ctx);

    if (!lsda)
        return _URC_CONTINUE_UNWIND;

    lsda_info info;
    parse_lsda_header(lsda, region_start, &info);

    /* Get IP relative to function start.
     * Subtract 1 because IP points to the instruction AFTER the call,
     * but we need to find the call site that contains the call. */
    uint32_t ip = vrs_get(ctx, 15) - region_start - 1;

    /* Find the call site entry for this IP */
    uint32_t landing_pad = 0;
    int32_t action_index = 0;
    int found = find_call_site(&info, ip, &landing_pad, &action_index);

    /* qembian: the phase logic below follows GCC's ARM personality (the template's did not unwind the frame
     * before _URC_CONTINUE_UNWIND, unwound it before installing its own landing pad, called __cxa_begin_catch
     * itself (the landing pad calls it again: drtaeabi's _Unwind_Complete aborts) and left r1, the landing
     * pad's selector, unset). Under the EHABI the personality unwinds its own frame when it lets the
     * exception pass; a landing pad runs in this frame with r0 = UCB, r1 = the matched type filter
     * (0 = cleanups only). */
    if (phase == _US_VIRTUAL_UNWIND_FRAME) {
        int32_t filter;
        void *matched;
        if (!forced && found && landing_pad && find_handler(&info, action_index, ucb, &filter, &matched)) {
            ucb->barrier_cache.sp = vrs_get(ctx, 13);
            ucb->barrier_cache.bitpattern[0] = (uint32_t)matched;
            ucb->barrier_cache.bitpattern[1] = landing_pad;
            ucb->barrier_cache.bitpattern[2] = (uint32_t)filter;
            return _URC_HANDLER_FOUND;
        }
    }
    else if (phase == _US_UNWIND_FRAME_STARTING) {
        if (!forced && ucb->barrier_cache.sp == vrs_get(ctx, 13)) {
            /* the handler frame found in phase 1 */
            vrs_set(ctx, 0, (uint32_t)ucb);
            vrs_set(ctx, 1, ucb->barrier_cache.bitpattern[2]);
            vrs_set(ctx, 15, ucb->barrier_cache.bitpattern[1]);
            return _URC_INSTALL_CONTEXT;
        }
        if (found && landing_pad) {
            /* cleanups (destructors) of this frame; the pad ends in __cxa_end_cleanup */
            __cxa_begin_cleanup(ucb);
            vrs_set(ctx, 0, (uint32_t)ucb);
            vrs_set(ctx, 1, 0);
            vrs_set(ctx, 15, landing_pad);
            return _URC_INSTALL_CONTEXT;
        }
    }
    else if (phase != _US_UNWIND_FRAME_RESUME)
        return _URC_FAILURE;

    if (__gnu_unwind_frame(ucb, ctx) != _URC_OK)
        return _URC_FAILURE;
    return _URC_CONTINUE_UNWIND;
}

/* ===== __gcc_personality_v0 ===== */
/* C personality routine — handles cleanup only (no catch).
 * Used by C code with __attribute__((cleanup)) or when
 * C functions appear in the unwind path.
 */

int __gcc_personality_v0(int state, _Unwind_Control_Block *ucb, _Unwind_Context *ctx)
{
    vrs_set(ctx, 12, (uint32_t)ucb);   /* qembian: as in __gxx_personality_v0 */
    int phase = state & _US_ACTION_MASK;

    /* qembian: as __gxx_personality_v0 (C code never catches; cleanups run in this frame, unwind otherwise) */
    if (phase == _US_UNWIND_FRAME_STARTING) {
        const uint8_t *lsda = (const uint8_t *)_Unwind_GetLanguageSpecificData(ctx);
        uint32_t region_start = _Unwind_GetRegionStart(ctx);
        if (lsda) {
            lsda_info info;
            parse_lsda_header(lsda, region_start, &info);
            uint32_t ip = vrs_get(ctx, 15) - region_start - 1;
            uint32_t landing_pad = 0;
            int32_t action_index = 0;
            if (find_call_site(&info, ip, &landing_pad, &action_index) && landing_pad) {
                __cxa_begin_cleanup(ucb);
                vrs_set(ctx, 0, (uint32_t)ucb);
                vrs_set(ctx, 1, 0);
                vrs_set(ctx, 15, landing_pad);
                return _URC_INSTALL_CONTEXT;
            }
        }
    }
    else if (phase != _US_VIRTUAL_UNWIND_FRAME && phase != _US_UNWIND_FRAME_RESUME)
        return _URC_FAILURE;

    if (__gnu_unwind_frame(ucb, ctx) != _URC_OK)
        return _URC_FAILURE;
    return _URC_CONTINUE_UNWIND;
}
