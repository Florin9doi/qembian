/*
 * The Nokia 6630's keypad on the OMAP MPUIO keyboard matrix, as its ekeyp.dll scans it [V Ghidra]: 4 steps
 * drive KBC bit 0..3 low (column words 0x7E 0x7D 0x7B 0x77, table 0x5008147A), 7 row bits (KBR, a pressed key
 * reads 0), scan code = table[step + row * 4] (0x5008145E). An entry is (host key, row, column = step, the
 * scan code it gives); tests/nokia6630_board_test.py checks each against the ROM table.
 * Host keys: digits, * (KP multiply / F7) and # (KP divide / F8), arrows, F1/F2 softkeys, Enter select,
 * F3 call (Yes), F4/Esc end (No), F5 Menu (0xB4, EStdKeyApplication0 [V run: opens the Menu]; F5 = Menu as on the other
 * EKA1 phones), F9 0xAA [I: a side key, nothing visible on the idle screen], Backspace C, F6 edit (pencil) [I].
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef NOKIA6630_KEYS_H
#define NOKIA6630_KEYS_H

typedef struct {
    int qcode;              /* QKeyCode, Q_KEY_CODE_* */
    unsigned char row, col, scan;
} Rm1Key;

#define RM1_KEYS(Q) { \
    { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, { Q(4), 5, 3, 0x34 }, \
    { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, { Q(8), 2, 3, 0x38 }, \
    { Q(9), 4, 0, 0x39 }, { Q(0), 6, 0, 0x30 }, \
    { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, { Q(DOWN), 1, 3, 0x11 }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, { Q(F9), 5, 1, 0xaa }, \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(F6), 6, 1, 0x12 }, { Q(F5), 6, 3, 0xb4 }, \
}

/*
 * The Nokia N70's ekeyp.dll (0x50085970) scans the same matrix with the same column words (0x50086F56) and
 * the same table (0x50086F3A) plus two keys the 6630 does not have: row 4 column 2 = 0xE3 and row 5 column 2
 * = 0xBA [V Ghidra]; which physical keys they are [I] (F10, F11 here).
 */
#define RM84_KEYS(Q) { \
    { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, { Q(4), 5, 3, 0x34 }, \
    { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, { Q(8), 2, 3, 0x38 }, \
    { Q(9), 4, 0, 0x39 }, { Q(0), 6, 0, 0x30 }, \
    { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, { Q(DOWN), 1, 3, 0x11 }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, { Q(F9), 5, 1, 0xaa }, \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(F6), 6, 1, 0x12 }, { Q(F5), 6, 3, 0xb4 }, \
    { Q(F10), 4, 2, 0xe3 }, { Q(F11), 5, 2, 0xba }, \
}

/*
 * The Nokia N90's ekeyp.dll (0x50095A10) scans 6 steps (column words 0x7E 0x7D 0x7B 0x77 0x6F 0x5F, 0x500982B4) x
 * 7 rows: scan code = table[step + row * 6] (0x5009828A; FUN_50096B60) [V Ghidra]. Steps 0-3 are the N70's
 * without 0xE3 / 0xBA; steps 4-5 add 0xE1 0xE0 (row 0) and 0xE2 0xE3 (row 1) [V run]: 0xE0 (F11) and 0xE1 (F13) the
 * display half's softkeys, "Options" and the other one, for the twisted display; 0xE2 (F14) the capture key half pressed
 * and 0xE3 (F10) fully, taken only while 0xE2 is down (CamMojave.app 0x506b2394).
 */
#define RM42_KEYS(Q) { \
    { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, { Q(4), 5, 3, 0x34 }, \
    { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, { Q(8), 2, 3, 0x38 }, \
    { Q(9), 4, 0, 0x39 }, { Q(0), 6, 0, 0x30 }, \
    { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, { Q(DOWN), 1, 3, 0x11 }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, { Q(F9), 5, 1, 0xaa }, \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(F6), 6, 1, 0x12 }, { Q(F5), 6, 3, 0xb4 }, \
    { Q(F11), 0, 5, 0xe0 }, { Q(F13), 0, 4, 0xe1 }, { Q(F14), 1, 4, 0xe2 }, { Q(F10), 1, 5, 0xe3 }, \
}

/*
 * The N90's side joystick ("SideJoystick", ekeyp.dll 0x50096420): five GPIO lines, Gpio4 bits 1-5 (module 3, the
 * names Gpio4_Bit1..5) -> scan codes 0xF3..0xF7, active low (the reader 0x500962B8 sends key-down on 0) [V Ghidra].
 */
typedef struct {
    int qcode;
    unsigned char module, line, scan;
} Rm1GpioKey;

#define RM42_GPIO_KEYS(Q) { \
    { Q(L), 3, 1, 0xf3 }, { Q(M), 3, 2, 0xf4 }, { Q(J), 3, 3, 0xf5 }, { Q(I), 3, 4, 0xf6 }, \
    { Q(K), 3, 5, 0xf7 }, \
}

/*
 * The Nokia E61i's ekeyp.dll scans 8 steps (column words 0xFFFE .. 0xFF7F) x 7 rows: scan code = table[step + row * 8]
 * (0xF806F900) [V Ghidra]. Letters give their capital ASCII code, except the twelve that carry a digit, * or #, which
 * give that one: R T Y U = 1 2 3 *, F G H J = 4 5 6 #, V B N M = 7 8 9 0. Host letters and digits both work. Enter =
 * select (0xA7), Tab = the keyboard's Enter (0x03). F6 F9 F10 F11 F12 F13 = 0xA3 0xAA 0xA2 0xE4 0xE0 0xBA [I which keys].
 */
#define RM227_KEYS(QK) { \
    { QK(Q), 3, 0, 0x51 }, { QK(W), 3, 1, 0x57 }, { QK(E), 2, 1, 0x45 }, { QK(A), 4, 0, 0x41 }, \
    { QK(S), 4, 1, 0x53 }, { QK(D), 3, 2, 0x44 }, { QK(Z), 5, 0, 0x5a }, { QK(X), 5, 1, 0x58 }, \
    { QK(C), 4, 2, 0x43 }, { QK(I), 2, 6, 0x49 }, { QK(O), 3, 6, 0x4f }, { QK(P), 3, 7, 0x50 }, \
    { QK(K), 3, 5, 0x4b }, { QK(L), 4, 6, 0x4c }, { QK(R), 1, 2, 0x31 }, { QK(T), 1, 3, 0x32 }, \
    { QK(Y), 1, 4, 0x33 }, { QK(U), 1, 5, 0x2a }, { QK(F), 2, 2, 0x34 }, { QK(G), 2, 3, 0x35 }, \
    { QK(H), 2, 4, 0x36 }, { QK(J), 2, 5, 0x7f }, { QK(V), 4, 3, 0x37 }, { QK(B), 3, 3, 0x38 }, \
    { QK(N), 3, 4, 0x39 }, { QK(M), 4, 4, 0x30 }, { QK(1), 1, 2, 0x31 }, { QK(2), 1, 3, 0x32 }, \
    { QK(3), 1, 4, 0x33 }, { QK(4), 2, 2, 0x34 }, { QK(5), 2, 3, 0x35 }, { QK(6), 2, 4, 0x36 }, \
    { QK(7), 4, 3, 0x37 }, { QK(8), 3, 3, 0x38 }, { QK(9), 3, 4, 0x39 }, { QK(0), 4, 4, 0x30 }, \
    { QK(KP_MULTIPLY), 1, 5, 0x2a }, { QK(F7), 1, 5, 0x2a }, { QK(KP_DIVIDE), 2, 5, 0x7f }, { QK(F8), 2, 5, 0x7f }, \
    { QK(LEFT), 0, 3, 0x0e }, { QK(RIGHT), 0, 5, 0x0f }, { QK(UP), 0, 6, 0x10 }, { QK(DOWN), 0, 7, 0x11 }, \
    { QK(F1), 1, 0, 0xa4 }, { QK(F2), 1, 7, 0xa5 }, { QK(KP_ENTER), 0, 4, 0xa7 }, { QK(HOME), 0, 4, 0xa7 }, \
    { QK(RET), 0, 4, 0xa7 }, { QK(F3), 2, 0, 0xc4 }, { QK(F4), 2, 7, 0xc5 }, { QK(ESC), 2, 7, 0xc5 }, \
    { QK(F5), 1, 1, 0xb4 }, { QK(BACKSPACE), 4, 7, 0x01 }, { QK(TAB), 5, 7, 0x03 }, { QK(SPC), 5, 3, 0x05 }, \
    { QK(SHIFT), 6, 1, 0x12 }, { QK(SHIFT_R), 6, 6, 0x13 }, { QK(CTRL_R), 5, 5, 0x17 }, { QK(ALT), 6, 7, 0x18 }, \
    { QK(ALT_R), 6, 0, 0x19 }, { QK(COMMA), 6, 2, 0x79 }, { QK(DOT), 6, 3, 0x7a }, { QK(SLASH), 5, 4, 0x7b }, \
    { QK(SEMICOLON), 4, 5, 0x7d }, { QK(APOSTROPHE), 5, 6, 0x7e }, { QK(F6), 0, 0, 0xa3 }, { QK(F9), 0, 2, 0xaa }, \
    { QK(F10), 0, 1, 0xa2 }, { QK(F11), 1, 6, 0xe4 }, { QK(F12), 5, 2, 0xe0 }, { QK(F13), 6, 4, 0xba }, \
}

/*
 * The Nokia E60's ekeyp.dll scans 6 steps (column words 0xFFFE .. 0xFFDF) x 5 rows: scan code = table[step + row * 6]
 * (0xF806CEBC) [V table; the E61i's code]. F6 = 0x12 (edit), F9 F10 F11 = 0xAA 0xA2 0xA3 [I which side keys].
 */
#define RM49_KEYS(Q) { \
    { Q(1), 2, 2, 0x31 }, { Q(2), 1, 2, 0x32 }, { Q(3), 0, 2, 0x33 }, { Q(4), 2, 3, 0x34 }, \
    { Q(5), 1, 3, 0x35 }, { Q(6), 0, 3, 0x36 }, { Q(7), 2, 4, 0x37 }, { Q(8), 1, 4, 0x38 }, \
    { Q(9), 0, 4, 0x39 }, { Q(0), 1, 5, 0x30 }, \
    { Q(KP_MULTIPLY), 2, 5, 0x2a }, { Q(F7), 2, 5, 0x2a }, { Q(KP_DIVIDE), 0, 5, 0x7f }, { Q(F8), 0, 5, 0x7f }, \
    { Q(LEFT), 3, 4, 0x0e }, { Q(RIGHT), 3, 3, 0x0f }, { Q(UP), 3, 2, 0x10 }, { Q(DOWN), 3, 5, 0x11 }, \
    { Q(F1), 2, 0, 0xa4 }, { Q(F2), 0, 0, 0xa5 }, { Q(RET), 3, 1, 0xa7 }, { Q(KP_ENTER), 3, 1, 0xa7 }, \
    { Q(F3), 2, 1, 0xc4 }, { Q(F4), 0, 1, 0xc5 }, { Q(ESC), 0, 1, 0xc5 }, { Q(F5), 3, 0, 0xb4 }, \
    { Q(BACKSPACE), 1, 1, 0x01 }, { Q(F6), 1, 0, 0x12 }, { Q(F9), 4, 5, 0xaa }, { Q(F10), 4, 4, 0xa2 }, \
    { Q(F11), 4, 3, 0xa3 }, \
}

/*
 * The other S60 3rd Edition phones on the E61i's board: the same scan code, scan code = table[step + row * steps]
 * [V Ghidra]; the tables below are generated from their ROMs. The E70's list is its keypad for the closed phone; the
 * QWERTY half behind an I2C keyboard chip is not there.
 */
/* Nokia N80 (ekeyp.dll table 0xF8070918, 4 steps x 7 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xAB F10 = 0xBA */
#define RM92_KEYS(Q) { \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, \
    { Q(DOWN), 1, 3, 0x11 }, { Q(F6), 6, 1, 0x12 }, { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, \
    { Q(0), 6, 0, 0x30 }, { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, \
    { Q(4), 5, 3, 0x34 }, { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, \
    { Q(8), 2, 3, 0x38 }, { Q(9), 4, 0, 0x39 }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F5), 6, 3, 0xb4 }, { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, \
    { Q(F9), 4, 2, 0xab }, { Q(F10), 5, 2, 0xba }, \
}

/* Nokia N92 (ekeyp.dll table 0xF80619C8, 6 steps x 6 rows) [V]; side keys by scan code only [I which]:
 * F15 = 0xB9 F14 = 0xB8 F16 = 0xBA F11 = 0xAB F13 = 0xB7 F9 = 0xA2 F17 = 0xE0 F12 = 0xB6 F10 = 0xA3 */
#define RM100_KEYS(Q) { \
    { Q(BACKSPACE), 0, 2, 0x01 }, { Q(LEFT), 1, 0, 0x0e }, { Q(RIGHT), 0, 1, 0x0f }, { Q(UP), 0, 0, 0x10 }, \
    { Q(DOWN), 1, 1, 0x11 }, { Q(KP_MULTIPLY), 5, 0, 0x2a }, { Q(F7), 5, 0, 0x2a }, { Q(0), 5, 2, 0x30 }, \
    { Q(1), 2, 0, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, { Q(4), 3, 0, 0x34 }, \
    { Q(5), 3, 1, 0x35 }, { Q(6), 3, 2, 0x36 }, { Q(7), 4, 0, 0x37 }, { Q(8), 4, 1, 0x38 }, \
    { Q(9), 4, 2, 0x39 }, { Q(KP_DIVIDE), 5, 3, 0x7f }, { Q(F8), 5, 3, 0x7f }, { Q(F1), 0, 4, 0xa4 }, \
    { Q(F2), 1, 4, 0xa5 }, { Q(RET), 1, 2, 0xa7 }, { Q(KP_ENTER), 1, 2, 0xa7 }, { Q(F5), 1, 3, 0xb4 }, \
    { Q(F3), 4, 4, 0xc4 }, { Q(F4), 2, 4, 0xc5 }, { Q(ESC), 2, 4, 0xc5 }, { Q(F9), 4, 5, 0xa2 }, \
    { Q(F10), 5, 5, 0xa3 }, { Q(F11), 3, 5, 0xab }, { Q(F12), 5, 4, 0xb6 }, { Q(F13), 4, 3, 0xb7 }, \
    { Q(F14), 3, 3, 0xb8 }, { Q(F15), 2, 3, 0xb9 }, { Q(F16), 3, 4, 0xba }, { Q(F17), 5, 1, 0xe0 }, \
}

/* Nokia E65 (ekeyp.dll, 6 steps x 6 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xA2 F10 = 0xA3 F11 = 0xAA F12 = 0xE0 F13 = 0xE1 F14 = 0xE2 F15 = 0xE3 */
#define RM208_KEYS(Q) { \
    { Q(BACKSPACE), 2, 3, 0x01 }, { Q(LEFT), 1, 1, 0x0e }, { Q(RIGHT), 1, 3, 0x0f }, { Q(UP), 0, 2, 0x10 }, \
    { Q(DOWN), 2, 2, 0x11 }, { Q(F6), 3, 5, 0x12 }, { Q(KP_MULTIPLY), 4, 3, 0x2a }, { Q(F7), 4, 3, 0x2a }, \
    { Q(0), 3, 3, 0x30 }, { Q(1), 5, 0, 0x31 }, { Q(2), 4, 0, 0x32 }, { Q(3), 3, 0, 0x33 }, \
    { Q(4), 5, 1, 0x34 }, { Q(5), 3, 1, 0x35 }, { Q(6), 4, 1, 0x36 }, { Q(7), 4, 2, 0x37 }, \
    { Q(8), 3, 2, 0x38 }, { Q(9), 5, 2, 0x39 }, { Q(KP_DIVIDE), 5, 3, 0x7f }, { Q(F8), 5, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 4, 0xa5 }, { Q(RET), 1, 2, 0xa7 }, { Q(KP_ENTER), 1, 2, 0xa7 }, \
    { Q(F5), 2, 1, 0xb4 }, { Q(F3), 2, 0, 0xc4 }, { Q(F4), 2, 4, 0xc5 }, { Q(ESC), 2, 4, 0xc5 }, \
    { Q(F9), 3, 4, 0xa2 }, { Q(F10), 4, 4, 0xa3 }, { Q(F11), 4, 5, 0xaa }, { Q(F12), 0, 3, 0xe0 }, \
    { Q(F13), 0, 1, 0xe1 }, { Q(F14), 1, 0, 0xe2 }, { Q(F15), 1, 4, 0xe3 }, \
}

/* Nokia N77 (ekeyp.dll, 5 steps x 7 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xA2 F10 = 0xA3 F11 = 0xBA F12 = 0xE3 F13 = 0xE6 */
#define RM194_KEYS(Q) { \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(LEFT), 1, 1, 0x0e }, { Q(RIGHT), 1, 4, 0x0f }, { Q(UP), 1, 2, 0x10 }, \
    { Q(DOWN), 1, 3, 0x11 }, { Q(F6), 6, 1, 0x12 }, { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, \
    { Q(0), 6, 0, 0x30 }, { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, \
    { Q(4), 5, 3, 0x34 }, { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, \
    { Q(8), 2, 3, 0x38 }, { Q(9), 4, 0, 0x39 }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F5), 6, 3, 0xb4 }, { Q(F3), 0, 2, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, \
    { Q(F9), 2, 4, 0xa2 }, { Q(F10), 6, 4, 0xa3 }, { Q(F11), 4, 2, 0xba }, { Q(F12), 5, 1, 0xe3 }, \
    { Q(F13), 3, 1, 0xe6 }, \
}

/* Nokia N75 (ekeyp.dll table 0xF8061868, 5 steps x 7 rows) [V]; side and cover music keys by scan code only [I which]:
 * F9 = 0xA2 F10 = 0xA3 F11 = 0xB6 F12 = 0xB8 F13 = 0xB9 F14 = 0xBA F15 = 0xE3 F16 = 0xE6 */
#define RM128_KEYS(Q) { \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, \
    { Q(DOWN), 1, 3, 0x11 }, { Q(F6), 6, 1, 0x12 }, { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, \
    { Q(0), 6, 0, 0x30 }, { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, \
    { Q(4), 5, 3, 0x34 }, { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, \
    { Q(8), 2, 3, 0x38 }, { Q(9), 4, 0, 0x39 }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F5), 6, 3, 0xb4 }, { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, \
    { Q(F9), 3, 4, 0xa2 }, { Q(F10), 5, 4, 0xa3 }, { Q(F11), 4, 4, 0xb6 }, { Q(F12), 2, 4, 0xb8 }, \
    { Q(F13), 6, 4, 0xb9 }, { Q(F14), 4, 2, 0xba }, { Q(F15), 5, 2, 0xe3 }, { Q(F16), 3, 1, 0xe6 }, \
}

/* Nokia E61 (ekeyp.dll at 0xF806C178, 8 steps x 7 rows) [V]: the E61i's keyboard with another row 0, without its
 * two extra keys (0xE0, 0xBA) */
#define RM89_KEYS(QK) { \
    { QK(Q), 3, 0, 0x51 }, { QK(W), 3, 1, 0x57 }, { QK(E), 2, 1, 0x45 }, { QK(A), 4, 0, 0x41 }, \
    { QK(S), 4, 1, 0x53 }, { QK(D), 3, 2, 0x44 }, { QK(Z), 5, 0, 0x5a }, { QK(X), 5, 1, 0x58 }, \
    { QK(C), 4, 2, 0x43 }, { QK(I), 2, 6, 0x49 }, { QK(O), 3, 6, 0x4f }, { QK(P), 3, 7, 0x50 }, \
    { QK(K), 3, 5, 0x4b }, { QK(L), 4, 6, 0x4c }, { QK(R), 1, 2, 0x31 }, { QK(T), 1, 3, 0x32 }, \
    { QK(Y), 1, 4, 0x33 }, { QK(U), 1, 5, 0x2a }, { QK(F), 2, 2, 0x34 }, { QK(G), 2, 3, 0x35 }, \
    { QK(H), 2, 4, 0x36 }, { QK(J), 2, 5, 0x7f }, { QK(V), 4, 3, 0x37 }, { QK(B), 3, 3, 0x38 }, \
    { QK(N), 3, 4, 0x39 }, { QK(M), 4, 4, 0x30 }, { QK(1), 1, 2, 0x31 }, { QK(2), 1, 3, 0x32 }, \
    { QK(3), 1, 4, 0x33 }, { QK(4), 2, 2, 0x34 }, { QK(5), 2, 3, 0x35 }, { QK(6), 2, 4, 0x36 }, \
    { QK(7), 4, 3, 0x37 }, { QK(8), 3, 3, 0x38 }, { QK(9), 3, 4, 0x39 }, { QK(0), 4, 4, 0x30 }, \
    { QK(KP_MULTIPLY), 1, 5, 0x2a }, { QK(F7), 1, 5, 0x2a }, { QK(KP_DIVIDE), 2, 5, 0x7f }, { QK(F8), 2, 5, 0x7f }, \
    { QK(LEFT), 0, 5, 0x0e }, { QK(RIGHT), 0, 3, 0x0f }, { QK(UP), 0, 4, 0x10 }, { QK(DOWN), 0, 6, 0x11 }, \
    { QK(F1), 1, 0, 0xa4 }, { QK(F2), 1, 7, 0xa5 }, { QK(KP_ENTER), 0, 7, 0xa7 }, { QK(HOME), 0, 7, 0xa7 }, \
    { QK(RET), 0, 7, 0xa7 }, { QK(F3), 2, 0, 0xc4 }, { QK(F4), 2, 7, 0xc5 }, { QK(ESC), 2, 7, 0xc5 }, \
    { QK(F5), 1, 1, 0xb4 }, { QK(BACKSPACE), 4, 7, 0x01 }, { QK(TAB), 5, 7, 0x03 }, { QK(SPC), 5, 3, 0x05 }, \
    { QK(SHIFT), 6, 1, 0x12 }, { QK(SHIFT_R), 6, 6, 0x13 }, { QK(CTRL_R), 5, 5, 0x17 }, { QK(ALT), 6, 7, 0x18 }, \
    { QK(ALT_R), 6, 0, 0x19 }, { QK(COMMA), 6, 2, 0x79 }, { QK(DOT), 6, 3, 0x7a }, { QK(SLASH), 5, 4, 0x7b }, \
    { QK(SEMICOLON), 4, 5, 0x7d }, { QK(APOSTROPHE), 5, 6, 0x7e }, { QK(F6), 0, 0, 0xa3 }, { QK(F9), 0, 2, 0xaa }, \
    { QK(F10), 0, 1, 0xa2 }, { QK(F11), 1, 6, 0xe4 }, \
}

/* Nokia N73 (ekeyp.dll table 0xF8061990, 5 steps x 7 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xA2 F14 = 0xE6 F11 = 0xBA F12 = 0xE2 F13 = 0xE3 F10 = 0xA3 */
#define RM133_KEYS(Q) { \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(LEFT), 1, 1, 0x0e }, { Q(RIGHT), 1, 4, 0x0f }, { Q(UP), 1, 2, 0x10 }, \
    { Q(DOWN), 1, 3, 0x11 }, { Q(F6), 6, 1, 0x12 }, { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, \
    { Q(0), 6, 0, 0x30 }, { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, \
    { Q(4), 5, 3, 0x34 }, { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, \
    { Q(8), 2, 3, 0x38 }, { Q(9), 4, 0, 0x39 }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F5), 6, 3, 0xb4 }, { Q(F3), 0, 2, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, \
    { Q(F9), 2, 4, 0xa2 }, { Q(F10), 6, 4, 0xa3 }, { Q(F11), 4, 2, 0xba }, { Q(F12), 5, 1, 0xe2 }, \
    { Q(F13), 5, 2, 0xe3 }, { Q(F14), 3, 1, 0xe6 }, \
}

/* Nokia N71 (ekeyp.dll table 0xF80608E8, 4 steps x 7 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xAA F10 = 0xBA */
#define RM67_KEYS(Q) { \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, \
    { Q(DOWN), 1, 3, 0x11 }, { Q(F6), 6, 1, 0x12 }, { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, \
    { Q(0), 6, 0, 0x30 }, { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, \
    { Q(4), 5, 3, 0x34 }, { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, \
    { Q(8), 2, 3, 0x38 }, { Q(9), 4, 0, 0x39 }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F5), 6, 3, 0xb4 }, { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, \
    { Q(F9), 5, 1, 0xaa }, { Q(F10), 5, 2, 0xba }, \
}

/* Nokia N91 (ekeyp.dll table 0xF8061BA8, 5 steps x 7 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xA2 F10 = 0xA3 F14 = 0xB8 F13 = 0xB7 F11 = 0xAA F15 = 0xB9 F12 = 0xB6 */
#define RM43_KEYS(Q) { \
    { Q(BACKSPACE), 6, 2, 0x01 }, { Q(LEFT), 0, 2, 0x0e }, { Q(RIGHT), 0, 3, 0x0f }, { Q(UP), 1, 2, 0x10 }, \
    { Q(DOWN), 1, 3, 0x11 }, { Q(F6), 6, 1, 0x12 }, { Q(KP_MULTIPLY), 4, 1, 0x2a }, { Q(F7), 4, 1, 0x2a }, \
    { Q(0), 6, 0, 0x30 }, { Q(1), 3, 2, 0x31 }, { Q(2), 2, 1, 0x32 }, { Q(3), 2, 2, 0x33 }, \
    { Q(4), 5, 3, 0x34 }, { Q(5), 3, 0, 0x35 }, { Q(6), 3, 3, 0x36 }, { Q(7), 2, 0, 0x37 }, \
    { Q(8), 2, 3, 0x38 }, { Q(9), 4, 0, 0x39 }, { Q(KP_DIVIDE), 4, 3, 0x7f }, { Q(F8), 4, 3, 0x7f }, \
    { Q(F1), 0, 0, 0xa4 }, { Q(F2), 0, 1, 0xa5 }, { Q(RET), 1, 0, 0xa7 }, { Q(KP_ENTER), 1, 0, 0xa7 }, \
    { Q(F5), 6, 3, 0xb4 }, { Q(F3), 1, 1, 0xc4 }, { Q(F4), 5, 0, 0xc5 }, { Q(ESC), 5, 0, 0xc5 }, \
    { Q(F9), 0, 4, 0xa2 }, { Q(F10), 1, 4, 0xa3 }, { Q(F11), 5, 1, 0xaa }, { Q(F12), 5, 4, 0xb6 }, \
    { Q(F13), 4, 4, 0xb7 }, { Q(F14), 4, 2, 0xb8 }, { Q(F15), 5, 2, 0xb9 }, \
}

/* Nokia E70 (ekeyp.dll table 0xF806F4D8, 7 steps x 7 rows) [V]; side keys by scan code only [I which]:
 * F9 = 0xAA */
#define RM10_KEYS(Q) { \
    { Q(BACKSPACE), 0, 5, 0x01 }, { Q(LEFT), 4, 5, 0x0e }, { Q(RIGHT), 4, 2, 0x0f }, { Q(UP), 4, 4, 0x10 }, \
    { Q(DOWN), 4, 3, 0x11 }, { Q(F6), 5, 3, 0x12 }, { Q(KP_MULTIPLY), 3, 3, 0x2a }, { Q(F7), 3, 3, 0x2a }, \
    { Q(0), 2, 3, 0x30 }, { Q(1), 3, 0, 0x31 }, { Q(2), 2, 0, 0x32 }, { Q(3), 1, 0, 0x33 }, \
    { Q(4), 3, 1, 0x34 }, { Q(5), 2, 1, 0x35 }, { Q(6), 1, 1, 0x36 }, { Q(7), 3, 2, 0x37 }, \
    { Q(8), 2, 2, 0x38 }, { Q(9), 1, 2, 0x39 }, { Q(KP_DIVIDE), 1, 3, 0x7f }, { Q(F8), 1, 3, 0x7f }, \
    { Q(F1), 3, 6, 0xa4 }, { Q(F2), 2, 6, 0xa5 }, { Q(RET), 4, 1, 0xa7 }, { Q(KP_ENTER), 4, 1, 0xa7 }, \
    { Q(F5), 5, 2, 0xb4 }, { Q(F3), 3, 5, 0xc4 }, { Q(F4), 5, 4, 0xc5 }, { Q(ESC), 5, 4, 0xc5 }, \
    { Q(F9), 5, 5, 0xaa }, \
}

/*
 * The E70's joystick is on five GPIO lines, active low (ekeyp.dll 0xF806F380: lines 30 33 34 35 39, bits 10 08 02 04 01)
 * [V table; which direction: the code table behind it, 0xF806F38A, I]. The arrows use the matrix.
 */
#define RM10_GPIO_KEYS(Q) { \
    { Q(KP_5), 1, 14, 0xa7 }, { Q(KP_4), 2, 1, 0x0e }, { Q(KP_8), 2, 2, 0x10 }, { Q(KP_6), 2, 3, 0x0f }, \
    { Q(KP_2), 2, 7, 0x11 }, \
}

/*
 * The E61i's joystick contacts are also on five GPIO lines, active low [V Ghidra, ekeyp.dll]; they only have to idle
 * high, the arrows go through the matrix. Directions [I].
 */
#define RM227_GPIO_KEYS(Q) { \
    { Q(KP_5), 1, 14, 0xa7 }, { Q(KP_4), 2, 1, 0x0e }, { Q(KP_6), 2, 2, 0x0f }, { Q(KP_8), 2, 3, 0x10 }, \
    { Q(KP_2), 2, 7, 0x11 }, \
}

#endif
