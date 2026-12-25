# Nokia 6681 (RM-57) bring-up

Firmware V 7.11.00. S60 2nd Edition FP2, Symbian 8.0a, **EKA1**: the [Nokia 6680](../nokia-6680-rm36/bring-up.md) for America, its
software a version on. It runs on the 6680's board (`nokia9500.c` `rm1_phone_6681`) with the 6630's keys, modem replies and
NAND layout, and with the phone's own DSP program. **No core patch** is applied, so `--dsp stub` has nothing to stand on here.

Marks: **[V]** verified in the firmware or by a run, **[I]** inferred. Workarounds: [../../hacks.md](../../hacks.md) "Nokia 6680".

## State (2026-12-25)

City / time / date queries, the **home screen** ("Offline") and the **Menu** grid; a second boot from the kept flash goes straight
to the home screen with the settings kept [V run]. Clock and date are right after a restart.

    python3 eka1/tools/ngage_phone.py --model nokia6681 --phone NAME [--fresh]     # the window
    python3 eka1/tools/ngage_sess.py -s NAME --model nokia6681 --flash FILE start  # a session

Not there: network and SIM. Not checked: sound, the camera (the 6630's model is connected) and the memory card.

## The images

`RM57_7.11.00.C0R` and `.V27`: `eka1/tools/xzip_core.py`, `rm1_nand.py` and `rom_manifest.py`, as for the 6680.

## Open doubts

- [inferred] The kernel addresses in `ngage_run.py` (fatal, current thread, containers, code) are copied from the 6680 and were not
  checked: catches and object lists of `ngage_sess.py` may be wrong.
