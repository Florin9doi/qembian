/* Copied from the owner's ~/work/symbian-clang/symbian.ld (proven on a real N95 with e32parse); used by
   tools/clang/symbian-clang.sh for every guest EXE/DLL link. */
/* Linker script for Symbian EXE/DLL via lld
   Produces a 2-LOAD-segment layout matching GCC ld output:
   - LOAD RX at 0x8000: .text, .emb_text, .plt, .got.plt, rodata, ARM unwind
   - LOAD RW at 0x400000: .data, .bss, .dynamic
   Key: .plt and .got.plt must be in code segment because elf2e32
   expects all import relocations to reference code addresses.
*/

PHDRS
{
  code PT_LOAD FLAGS(5);    /* PF_R | PF_X */
  data PT_LOAD FLAGS(6);    /* PF_R | PF_W */
  dynamic PT_DYNAMIC FLAGS(4);
  arm_exidx 0x70000001 FLAGS(4);  /* PT_ARM_EXIDX, PF_R */
}

SECTIONS
{
  . = 0x8000;

  /* qembian: the code segment base as a section-relative symbol (the template had `= 0x8000` in .ARM.exidx,
     an absolute symbol: lld then emits no relocation for it and the exception descriptor kept 0x8000) */
  .text : { PROVIDE_HIDDEN("Image$$ER_RO$$Base" = .); *(.text .text.*) } :code
  .emb_text : { *(.emb_text) } :code
  .plt : { *(.plt) } :code
  .got : { *(.got) } :code
  .got.plt : { *(.got.plt) } :code
  .constdata : { *(.constdata .constdata.*) } :code
  .rodata : { *(.rodata .rodata.*) } :code

  .init_array : {
    PROVIDE_HIDDEN(__init_array_start = .);
    PROVIDE_HIDDEN("SHT$$INIT_ARRAY$$Base" = .);
    KEEP(*(.init_array .init_array.*))
    PROVIDE_HIDDEN(__init_array_end = .);
    PROVIDE_HIDDEN("SHT$$INIT_ARRAY$$Limit" = .);
  } :code
  .fini_array : {
    PROVIDE_HIDDEN(__fini_array_start = .);
    KEEP(*(.fini_array .fini_array.*))
    PROVIDE_HIDDEN(__fini_array_end = .);
  } :code

  .ARM.extab : { *(.ARM.extab .ARM.extab.*) } :code
  .ARM.exidx : {
    PROVIDE_HIDDEN(".ARM.exidx$$Base" = .);
    __exidx_start = .;
    *(.ARM.exidx .ARM.exidx.*)
    __exidx_end = .;
    PROVIDE_HIDDEN(".ARM.exidx$$Limit" = .);
  } :code :arm_exidx

  .dynsym : { *(.dynsym) } :code
  .gnu.hash : { *(.gnu.hash) } :code
  .hash : { *(.hash) } :code
  .dynstr : { *(.dynstr) } :code
  .rel.dyn : { *(.rel.dyn) } :code
  .rel.plt : { *(.rel.plt) } :code
  /* qembian: .dynamic stays in the code segment (the template had it in data): it is link-time metadata
     for elf2e32 only, and in data it gave every image (DLLs too) a writable data segment */
  .dynamic : { *(.dynamic) } :code :dynamic

  PROVIDE_HIDDEN("Image$$ER_RO$$Limit" = .);

  . = 0x400000;

  .data : { *(.data .data.*) } :data
  .bss : { *(.bss .bss.* COMMON) } :data
}
