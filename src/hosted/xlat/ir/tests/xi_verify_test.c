/* xi_verify_test.c: hand-made IR blocks against xi_verify (review 2026-12-02, finding 5; tests/xlat_ir_verify_test.py).
 * The verifier checked textual definition order only: a forward branch that skipped a definition and reached a later use
 * passed. Each case is a small block and the status it must get. Prints "case NAME ok|FAIL" and "failures N". Original
 * work for qembian. */
#include <stdio.h>
#include <string.h>
#include "xi.h"

static xi_op Ops[64];
static xi_insninfo Insns[4];
static xi_block B;
static int Fails;

static void begin(uint16_t ntemps, uint16_t nlabels)
{
	xi_init(&B, 0x1000, 0, Ops, 64, Insns, 4);
	memset(Ops, 0, sizeof Ops);
	B.ninsns = 1;
	B.ntemps = ntemps;
	B.nlabels = nlabels;
}
static xi_op *op(uint8_t code, uint8_t width, xi_temp dst, xi_temp s0, xi_temp s1, xi_temp s2, uint32_t imm)
{
	xi_op *o = &Ops[B.nops++];
	o->op = code;
	o->width = width;
	o->dst = dst;
	o->src[0] = s0;
	o->src[1] = s1;
	o->src[2] = s2;
	o->a.imm = imm;
	return o;
}
static void k(xi_temp t, uint32_t v) { op(XI_CONST, XI_W32, t, 0, 0, 0, v); }
static void exit_(void) { xi_op *o = op(XI_EXIT, 0, 0, 0, 0, 0, 0); o->a.exit.target = 0x2000; }
static void expect(const char *name, xi_status want)
{
	xi_status st = xi_verify(&B);
	printf("case %s %s", name, st == want ? "ok\n" : "FAIL");
	if (st != want) {
		printf(" (got %s, want %s)\n", xi_status_name(st), xi_status_name(want));
		Fails++;
	}
}

int main(void)
{
	/* straight line */
	begin(1, 0); k(1, 5); op(XI_SET, 0, 0, 1, 0, 0, 0); exit_();
	expect("straight", XI_OK);

	/* the review's probe: a branch skips CONST t2, then SET r0, t2 */
	begin(2, 1); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); k(2, 7); op(XI_LABEL, 0, 0, 0, 0, 0, 0);
	op(XI_SET, 0, 0, 2, 0, 0, 0); exit_();
	expect("regression_branch_skips_definition", XI_BAD);

	/* defined before the branch, used after the label */
	begin(2, 1); k(1, 1); k(2, 7); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); op(XI_LABEL, 0, 0, 0, 0, 0, 0);
	op(XI_SET, 0, 0, 2, 0, 0, 0); exit_();
	expect("defined_before_branch", XI_OK);

	/* defined and used inside the skipped part */
	begin(2, 1); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); k(2, 7); op(XI_SET, 0, 0, 2, 0, 0, 0);
	op(XI_LABEL, 0, 0, 0, 0, 0, 0); exit_();
	expect("used_inside_skipped_part", XI_OK);

	/* nested: an outer branch skips past an inner label; the definition sits between them */
	begin(3, 2); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 1); op(XI_BRANCH_IFNOT, 0, 0, 1, 0, 0, 0); k(2, 3);
	op(XI_LABEL, 0, 0, 0, 0, 0, 0); op(XI_LABEL, 0, 0, 0, 0, 0, 1); op(XI_SET, 0, 0, 2, 0, 0, 0); exit_();
	expect("regression_outer_branch_skips_definition", XI_BAD);

	/* a branch out of the skipped part after its definition, both to the same label: still skipped by the first */
	begin(3, 1); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); k(2, 3); op(XI_BRANCH_IF, 0, 0, 2, 0, 0, 0);
	k(3, 4); op(XI_LABEL, 0, 0, 0, 0, 0, 0); op(XI_SET, 0, 0, 2, 0, 0, 0); exit_();
	expect("regression_second_branch_does_not_help", XI_BAD);

	/* every path through the definition: a skip that lands before it */
	begin(3, 1); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); k(3, 9); op(XI_SET, 0, 0, 3, 0, 0, 1);
	op(XI_LABEL, 0, 0, 0, 0, 0, 0); k(2, 3); op(XI_SET, 0, 0, 2, 0, 0, 0); exit_();
	expect("definition_after_the_merge", XI_OK);

	/* a label only branched to (after an exit): uses what dominates the branch */
	begin(2, 1); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); exit_(); op(XI_LABEL, 0, 0, 0, 0, 0, 0);
	op(XI_SET, 0, 0, 1, 0, 0, 0); exit_();
	expect("label_after_exit_uses_dominator", XI_OK);

	/* ... but not what came after the branch on the fall-through path */
	begin(2, 1); k(1, 1); op(XI_BRANCH_IF, 0, 0, 1, 0, 0, 0); k(2, 2); exit_(); op(XI_LABEL, 0, 0, 0, 0, 0, 0);
	op(XI_SET, 0, 0, 2, 0, 0, 0); exit_();
	expect("regression_label_after_exit_uses_fallthrough_def", XI_BAD);

	/* code nothing reaches (a label after an exit that no branch names) is not checked for dominance */
	begin(2, 2); k(1, 1); exit_(); op(XI_LABEL, 0, 0, 0, 0, 0, 0); op(XI_SET, 0, 0, 1, 0, 0, 0); exit_();
	expect("unreachable_code", XI_OK);

	/* use before any definition: still refused */
	begin(1, 0); op(XI_SET, 0, 0, 1, 0, 0, 0); k(1, 1); exit_();
	expect("use_before_definition", XI_BAD);

	/* widths */
	begin(2, 0); k(1, 1); op(XI_SPLIT_LO, XI_W32, 2, 1, 0, 0, 0); exit_();
	expect("regression_split_of_32_bit", XI_BAD);
	begin(3, 0); k(1, 1); k(2, 2); op(XI_JOIN, XI_W64, 3, 1, 2, 0, 0); op(XI_SET, 0, 0, 3, 0, 0, XI_D0); exit_();
	expect("join_to_d_register", XI_OK);
	begin(1, 0); k(1, 1); op(XI_SET, 0, 0, 1, 0, 0, XI_D0); exit_();
	expect("regression_32_bit_into_d_register", XI_BAD);
	begin(2, 0); k(1, 0x100); k(2, 5);
	{ xi_op *o = op(XI_STORE, 0, 0, 1, 0, 2, 0); o->a.mem.kind = XI_MEM_U64; o->a.mem.offset = 0; }
	exit_();
	expect("regression_64_bit_store_of_32_bit_value", XI_BAD);
	begin(3, 0); k(1, 1); k(2, 2); op(XI_ADD, XI_W64, 3, 1, 2, 0, 0); exit_();
	expect("regression_64_bit_add_of_32_bit_values", XI_BAD);

	printf("failures %d\n", Fails);
	return Fails != 0;
}
