# Symbian on Android without QEMU (project `android-app`)

The Nokia 808 as an unrooted Android app on the hosted-arm64 kernel and translator (`../arm64/`).

| File | What |
|---|---|
| `plan.md` | **the contract**: goal, settled facts, open questions with their tests, app architecture, milestones M0–M6, the M1 probe |
| `m1-report.md` | M1 done 2026-12-02: the S23's facts, probe, cold/warm WSERV, XLAT lines, the start-up reset |
| `seccomp-audit.md` | M0: every system call of the a64 phone against Android's app filter (all allowed, Android 13-16) |
| `hacks.md` | this project's shortcuts, guesses and surprises |
| `../arm64/android.md` | the first assessment (possible / not possible, root, compared with QEMU); plan.md supersedes it where they differ |

Code: `android-hosted/` (the app, `org.qembian.hosted`; `android/` is the QEMU app), `tools/hosted/android/` (firmware pack,
seccomp audit, probe parser, `m1.sh`), the nucleus's checks and probe (`src/hosted/nucleus/nu_check.c`, `nu_probe.c`).
The phone itself is the a64 `kn_efile` (`../arm64/README.md`).
