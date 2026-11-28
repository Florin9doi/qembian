/* abort() for the EH personality's last resort (ehabi.c, an unknown LSDA encoding): User::Invariant() panics
 * the thread. Its own archive member, so a raw blob that pulls only the arithmetic helpers needs no EUSER. */
extern void _ZN4User9InvariantEv(void) __attribute__((noreturn));
__attribute__((weak, noreturn)) void abort(void) { _ZN4User9InvariantEv(); }
