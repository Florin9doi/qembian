# DCT4 NOS descrambling (Nokia 6600 NHL-10, N-Gage QD RH-29)

Answers Q20 for the 6600 (docs/eka1-ngage-questions.md). Tool: `eka1/tools/nos_descramble.py`; tests:
`tests/nos_descramble_test.py`. Recovered from the 6600 flash image alone, with our own code. The only public
description (TriX `fmt_dct4crypt.c`, GPL) has the same kind of scheme, but its constants (DCT4 6610) do not fit this
chip. The owner confirmed (2026-11-25) that an own implementation of the scheme is fine.

## Result

- [V] The 6600's ROM 0xA000..0x29C000 (the bootstrap's variant words: NOS start and end) is scrambled. The
  descrambled image matches the bootstrap's stored MD5 (`88e6c388...`, ROM 0x8f18, range 0x50009000..0x515FEFFF):
  the digest is over the descrambled image, which settles Q12 for the 6600. Entry 0x52882024 (ROM 0x82024) is ARM
  code (`b`, `mov`s, `stmfd sp!, {r4-r7, lr}`).
- [V] Scheme, per 16-bit word at ROM offset a: `z = w ^ A(a) ^ 0x336f`, w = big-endian byte pair;
  plaintext p = D z over GF(2), stored little-endian. A(a) = one mask per address bit (1..21) plus masks for 27
  address-bit pairs. D: every row weight 2 except one (bit 11) of weight 1, the structure of the 6610 tables.
- [V] N-Gage QD RH-29: the same constants, its own range 0xA000..0x2AD000 (its bootstrap's variant words); its stored
  digest (0x50009000..0x51164FFF) matches too. A first try with end 0x2AC000 failed and looked like another key.

## How it was found (for the next DCT4 image)

1. **Address part.** Flipping one address bit XORs the cipher by a fixed mask wherever the plaintext repeats: peak
   of `w[a] ^ w[a ^ 2^k]`. Pair terms show as peaks that split when another address bit is fixed. Check: zero is
   the most common word under every address-bit pair.
2. **Known plaintext.** Literal-pool pointers give exact columns: RAM 0x8000xxxx, NOS code and data 0x528x..0x52Ax
   (high halves; the decoded set must be the contiguous code range). Only bits that vary across a pointer range
   are pinned this way: a bit that is always set (bit 7 in 0x52Ax) is not.
3. **Instruction groups.** Grouping high-half-only cipher values modulo the known low-byte columns gives one group
   per (high byte, bit 6). The ARM ones read by their low-byte profile: E59F/E59D/E58D (ldr pc, ldr sp, str sp),
   E1A0 (mov), E3A0 (mov imm). Verify each with its low halves (mov: Rd<<12|Rm, bits 4-11 zero; cmp: Rd and rot 0;
   pool loads: offset 4-aligned). Two guesses (stmfd, a column from them) failed exactly this check.
4. **Solve D by rows.** Each exact pair (z, p) fixes `parity(row_b & z) = p_b` for all 16 rows. Twenty pairs
   (pointers, the ARM high halves) plus the weight-2 row prior left 900 candidates; one matched the MD5.

## Traps that cost hours

- The NOS has large ARM stretches. Thumb yardsticks (BL pair counts, the 6630 MCUSW as a reference corpus,
  Walsh spectra against it) misled every statistical fit.
- Even-lag repetition does not prove ARM code: the 6600's Thumb Symbian code shows it too.
- A reference likelihood with erased flash (0xFFFF, 26% of the 6630 image) in it distorts every score.
