Open .ino file in Arduino IDE for Arduino Nano

## Commands

Typed at the Apple-1's prompt. Typed keys go to the 6502 as usual; when a line turns out to be one
of these commands, the Nano sends rubouts at Return so the 6502 discards it, then acts on it.

| Command | What it does |
|---|---|
| `CATALOG` | Lists the .BAS and .BIN files on the SD card. |
| `LOAD name` | Types the whole file into the Apple-1. |
| `LOAD name range` | Types only part of the file (see below). |
| `KEYDELAY [ms]` | Shows or sets the pause after each typed key (default 0). |
| `LINEDELAY [ms]` | Shows or sets the pause after each typed Return (default 0). |
| `OUTDELAY [ms]` | Shows or sets the minimum time between output characters (default 16, about the Apple-1's 60 characters per second). |

The delays take 0-32767 and are saved in EEPROM, so they survive a reset. The keys LOAD sends from
the file ignore all three: each waits for the 6502 to read it.

### LOAD

- A full `.BAS` load replaces the program in memory, like LOAD in Applesoft or GW-BASIC: it sends
  `E000R` (starts BASIC from the monitor; at the BASIC prompt it's only a SYNTAX ERR) and then
  `SCR`. LOMEM and HIMEM keep their values, as with a typed `SCR`.
- A `.BAS` range selects lines by BASIC line number and adds them to the program in memory, like
  GW-BASIC's MERGE. The forms follow Applesoft's LIST: `n` (line n), `n,m` (n to m), `n,` (n to
  the end), `,m` (the start to m). A range with no matching lines loads nothing.
- A range load enters BASIC with the warm start `E2B3R`, which keeps the program but needs BASIC
  to have been started already. After power-on, or after running a machine-language program, start
  BASIC first (`E000R` or a full load).
- A `.BIN` load starts the monitor (`CALL -151`) and types the file. A `.BIN` range counts the
  file's non-blank lines, not addresses. Lines that start with `:` store at the monitor's current address, so if
  the range skips the line that sets the address, its bytes go wherever the monitor already was.
- Apple-1 BASIC drops a line longer than 128 characters (it prints `\`); LOAD sends it anyway.

### Pasting

Keys typed or pasted outside LOAD don't wait for the 6502 to read them. A long paste needs the
terminal's own per-character delay: at 38400 baud characters arrive faster than the Nano sends them
on, and its 64-byte serial buffer overflows. KEYDELAY only slows the Nano further.

### OUTDELAY 0 and the VGA terminal

With OUTDELAY 0 the Nano sends output at the full 38400 baud (about 3800 characters per second)
for as long as the 6502 keeps printing. The Nano itself loses nothing: when its send buffer is
full, it waits, and so does the 6502. The on-board VGA terminal (PIC32Terminal) can't draw a
continuous stream that fast: its main loop takes one character per pass and scrolls the whole
screen buffer in software at each new line. The backlog collects in its receive buffer, which has
no full check and no flow control. When it fills, the write position catches up with the read
position, the buffer looks empty, and everything waiting in it is discarded at once: 1020
characters with 36 lines, 9660 with 24.

Seen with `10 PRINT "APPLE 1 ";` / `20 GOTO 10`: about ten lines line up, then about ten are
shifted by 4 characters (`E 1 APPLE 1 ... APPL`), back and forth. Each overflow drops 1020
characters, and 1020 = 127 x 8 + 4, so with an 8-character pattern each loss shows as a 4-character
shift. With OUTDELAY 1 or more, output stays at or below 1000 characters per second, which the
terminal keeps up with; no losses were seen at 1 and up.

## Board modification: PHI2 to Nano D8

This sketch expects one added wire: from expansion header P1 pin 2 (PHI2, the 6502 clock) to Nano
D8 (J6 pin 11, unconnected on the PCB).

### Why

The Nano acknowledges each character from the 6502 with a rising edge on the PIA's CB1 (RDA, Nano
D5). The Nano's clock is unrelated to the 6502's, so that edge lands at a random point in the 6502's
clock cycle. When it lands near PHI2's rising edge while the 6502 is polling the PIA for "display
busy", the 6502's next write makes no DA edge, and that character never reaches the Nano. Without
the wire, about 1 character in 5000 was lost.

Measured by timing the edge against PHI2 (1 MHz, rising edges 1000 ns apart):

| Acknowledgment edge after PHI2 rises | Characters lost |
|---|---|
| 406-656 ns (around the falling edge) | none |
| 656-906 ns | none |
| 906-1156 ns (across the next rising edge) | about 6 times the rate without the wire |

With the wire, the sketch raises RDA at a fixed point in the cycle, 344-406 ns away from both
rising edges (`rda_rise_synced()`, `ACK_SYNC_NOPS`). That doesn't depend on PHI2's duty cycle.

### Without the wire

D8's pull-up holds it high, the sketch's wait for a PHI2 edge gives up after 2.5 µs, and RDA is
raised unsynchronized about 3 µs late. Everything works, but about 1 character in 5000 can be lost.

## The DA signal and capacitor C2

### The circuit

When the 6502 writes a character to the PIA's port B, the PIA drives CB2 low (write strobe mode,
set up by the Woz monitor). The Nano's acknowledgment, a rising edge on CB1 (RDA, Nano D5), returns
CB2 high.

On the OpenAC-1, CB2 goes through an inverter (U5A, 74HCT04) and then a 10 nF capacitor (C2) in
series to a node shared by PB7 and Nano D3 (DA). PB7 is the 6502's "display busy" bit: the monitor
and BASIC wait for it to read low before writing the next character. Nothing else connects to that
node, so no resistor holds it at a level.

The original Apple-1 has no capacitor there. Its processor schematic (drawing 00101, sheet 2) shows
CB2 going through a 7400 gate wired as an inverter, straight to PB7 and to the terminal's DA input.
C2 appears in replica designs that replace the Apple-1's hardware terminal with a microcontroller:
Tom Owad's, the RC6502 and the OpenAC-1. None of them documents why. A plausible reason is that it
lets the 6502 carry on when nothing acknowledges (no I/O handler, or one that is resetting or being
reprogrammed): output is dropped instead of the 6502 waiting.

### What the capacitor means for DA

DA is not a held logic level. A write sends a step up through the capacitor and the acknowledgment a
step down. In between, the node keeps only the capacitor's charge, which drifts with the leakage of
the PB7 input and the Nano pin. Two failures are possible in principle:

- A character held unacknowledged for too long: PB7 fades below its 2.0 V input-high level, the
  6502 sees "not busy" and writes its next character. CB2 is still low, so there is no new edge, and
  that character is lost.
- An idle node that drifts upward past PB7's 0.8 V input-low level: the 6502 sees "busy" and waits
  at its next character indefinitely. Firmware can't prevent this, because the Nano has to leave
  the node floating to see the next write.

Datasheet leakage limits are up to 10 µA for an MC6821's port B inputs, ±0.1 µA for a W65C21's, and
1 µA for an ATmega328P pin. At the MC6821 limit, 10 nF can drift about 1 V per millisecond.

### Measured

On an MC6821P board that had been powered for over a day:

- A held character kept DA high, and the 6502 waiting, for the full hold every time: 21 holds of 10
  ms to 1 s. That puts the node's leakage at roughly 20 nA or less. The firmware holds a character
  for at most OUTDELAY (16 ms by default).
- 375 idle-watchdog checks over typing, LIST, a running program and LOADs all found DA low.

Neither failure has been seen.

### How the firmware handles it

- It never acknowledges a character it hasn't read.
- The idle watchdog and the key-retry path only recover a character whose DA edge was missed, and
  only when no character is held, DA is high, and at least 100 µs have passed since the last
  acknowledgment. The measured hold time (over 1 s) is longer than the watchdog's idle time (about
  half a second), so a missed character still shows as DA high when it looks.
- On a board whose DA drifted upward while idle, the 6502 would freeze, and the last character
  would repeat about every half second.

### Optional: bridging C2

A wire across C2 makes DA the inverted CB2 level, as on the original Apple-1. Both failures above
then can't happen, with any PIA. This has not been tested, and the board is meant to be built as
designed. Only consider it with firmware that acknowledges every character and never drives D3,
like this sketch:

- A handler that drives the DA line would fight the 74HCT04's output.
- A handler that doesn't acknowledge every character would leave the 6502 waiting instead of
  dropping output.
- Even with this sketch, output while the Nano starts up (about 2 s after a reset or a serial
  connection) or during a firmware upload waits instead of being dropped.

### Sources

- Apple-1 Operation Manual (1976), processor section schematic:
  https://archive.org/details/Apple-1_Operation_Manual_1976_Apple_a
- MC6821 datasheet: https://git.applefritter.com/Apple-1-HW/RC6502-Apple-1-Replica/raw/branch/master/documentation/datasheets/MC6821.pdf
- W65C21 DC characteristics: https://datasheetq.com/pdf-html/691834/ETC1/13page/W65C21S.html?lang=en
- ATmega328P DC characteristics: https://elcodis.com/parts/1311880/ATMEGA328P-PU_p316.html
- Discussion of this capacitor in the RC6502: https://6502.org/forum/viewtopic.php?f=12&t=7059
