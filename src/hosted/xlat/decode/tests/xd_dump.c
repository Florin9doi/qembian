/* xd_dump: host test tool. stdin lines "A|T ADDR(hex) BYTES(hex) AVAIL OPTS" -> one line of key=value per
 * instruction with every xd_insn member (tests/xlat_decode_test.py, gen_decoder.py --coverage). Hosted C. */
#include <stdio.h>
#include <string.h>

#include "xd.h"

static const char *const flag_names[] = {
    "S", "COND", "WRITES_PC", "READS_PC", "BRANCH", "LINK", "EXCHANGE", "ISA_SWITCH", "INDIRECT", "MEM_READ",
    "MEM_WRITE", "EXCLUSIVE", "UNPREDICTABLE", "SBO_IGNORED", "IMM_CARRY", "LITERAL", "SPLIT_BL", "USER_NOP",
    "VFP", "SETS_Q", "SETS_GE", "MSR_IMM", "IMM_OPERAND", "FLDMX",
};

int main(void)
{
    char isa[4], hex[64];
    unsigned addr, avail, opts;
    while (scanf("%3s %x %63s %u %u", isa, &addr, hex, &avail, &opts) == 5) {
        uint8_t b[32];
        unsigned n = (unsigned)strlen(hex) / 2;
        for (unsigned i = 0; i < n && i < sizeof b; i++)
            sscanf(hex + 2 * i, "%2hhx", &b[i]);
        xd_insn o;
        xd_status st = xd_decode(addr, isa[0] == 'A' ? XD_ISA_ARM : XD_ISA_THUMB, b, avail, opts, &o);
        printf("status=%s", xd_status_name(st));
        if (st != XD_OK) {
            printf("\n");
            continue;
        }
        printf(" op=%s form=%s undef=%s size=%u isa=%u cond=%u raw=%u pc_read=%u imm=%u imm2=%u imm3=%u target=%u"
               " reglist=%u rd=%u rn=%u rm=%u rs=%u ra=%u rdhi=%u rdlo=%u rt2=%u vd=%u vn=%u vm=%u vdbl=%u"
               " shift.type=%u shift.amount=%u shift.rs=%u mem.kind=%u mem.base=%u mem.index=%u mem.size=%u"
               " mem.sign=%u mem.add=%u mem.pre=%u mem.wback=%u mem.user=%u mem.count=%u mem.ishift.type=%u"
               " mem.ishift.amount=%u mem.ishift.rs=%u mem.offset=%u mem.addr=%u cp.num=%u cp.opc1=%u cp.crn=%u"
               " cp.crm=%u cp.opc2=%u flags=",
               xd_op_name(o.op), xd_form_name(o.form), xd_undef_name(o.undef), o.size, o.isa, o.cond, o.raw,
               o.pc_read, o.imm, o.imm2, o.imm3, o.target, o.reglist, o.rd, o.rn, o.rm, o.rs, o.ra, o.rdhi, o.rdlo,
               o.rt2, o.vd, o.vn, o.vm, o.vdbl, o.shift.type, o.shift.amount, o.shift.rs, o.mem.kind, o.mem.base,
               o.mem.index, o.mem.size, o.mem.sign, o.mem.add, o.mem.pre, o.mem.wback, o.mem.user, o.mem.count,
               o.mem.ishift.type, o.mem.ishift.amount, o.mem.ishift.rs, o.mem.offset, o.mem.addr, o.cp.num,
               o.cp.opc1, o.cp.crn, o.cp.crm, o.cp.opc2);
        const char *sep = "";
        for (unsigned i = 0; i < sizeof flag_names / sizeof flag_names[0]; i++)
            if (o.flags & (1u << i)) {
                printf("%s%s", sep, flag_names[i]);
                sep = ",";
            }
        printf("\n");
    }
    return 0;
}
