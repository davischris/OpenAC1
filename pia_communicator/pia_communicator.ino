#include <SPI.h>
#include <MCP23S17.h>
#include <SD.h>
#include <EEPROM.h>

#define KBD_INTERRUPT_ENABLE true
#define KBD_SEND_TIMEOUT_MS 2000

#define IO_SS 10

#define IO_VIDEO 0
#define IO_VIDEO_D0 0
#define IO_VIDEO_D6 6
#define VIDEO_RDA 5
#define VIDEO_DA 3
// PHI2 (the 6502 clock, from expansion header P1 pin 2) wired to D8, used to time acknowledgments.
#define PHI2_SYNC 8
// Acknowledgment timing in Nano clocks (see rda_rise_synced()). 2 is the tested value; settings
// that move the edge near PHI2's rising edge (10 was tested) lose characters.
#define ACK_SYNC_NOPS 2
#define STR2(x) #x  // turns ACK_SYNC_NOPS into text for the .rept in rda_rise_synced()
#define STR(x) STR2(x)

#define IO_KBD 1
#define IO_KBD_D0 8
#define IO_KBD_D6 14
#define IO_KBD_DA 15
#define KBD_READY 2
#define KBD_STROBE 7    //was 4, needed to free up for sd module
#define LED 13
#define CLRSCR 6

// Default delays (ms). Each can be changed at run time with the command shown, and the change is
// saved in EEPROM (see load_settings()). LOAD ignores all three: each of its keys waits for the 6502
// to read it, so it runs at full speed. Keys sent outside LOAD (typing, pasting) don't wait for the
// read. A long paste needs the terminal's own per-character delay: at 38400 baud characters arrive
// faster than the Nano sends them on, and its 64-byte serial buffer overflows (a KEYDELAY only slows
// the Nano further).
// Minimum time between characters sent to the video terminal (OUTDELAY). A real Apple-1 displayed
// at most 60 characters per second (one per video frame, 16.7 ms); 16 is the closest whole value.
#define VIDEO_CHARACTER_DELAY 16
// How long to delay after sending a character to the PIA/6802 (KEYDELAY)
#define PIA_CHARACTER_DELAY 0
// How long to delay after writing a full line to the PIA/6802 (LINEDELAY)
#define PIA_LINE_DELAY 0

static int delay_after_line_ms = PIA_LINE_DELAY;
static int delay_after_key_ms = PIA_CHARACTER_DELAY;
static int delay_after_output_ms = VIDEO_CHARACTER_DELAY;

// The delays as saved in EEPROM. SETTINGS_MAGIC marks a saved copy (a new Nano's EEPROM reads all
// 0xFF); change it if this layout changes, so an older copy isn't misread.
#define SETTINGS_ADDR 0
#define SETTINGS_MAGIC 0xAC01
struct saved_settings {
  uint16_t magic;
  int key_ms;
  int line_ms;
  int output_ms;
};

// Saves the current delays. EEPROM.put() only writes the bytes that differ, so setting a delay to
// the value it already has costs no write (each EEPROM byte is rated for 100,000 writes).
static void save_settings(void) {
  saved_settings s = { SETTINGS_MAGIC, delay_after_key_ms, delay_after_line_ms,
                       delay_after_output_ms };
  EEPROM.put(SETTINGS_ADDR, s);
}

// Restores the delays saved by save_settings(), so they survive a reset (the Nano resets whenever
// the terminal opens its serial port). Keeps the defaults if nothing valid is saved.
static void load_settings(void) {
  saved_settings s;
  EEPROM.get(SETTINGS_ADDR, s);
  if (s.magic != SETTINGS_MAGIC || s.key_ms < 0 || s.line_ms < 0 || s.output_ms < 0) {
    return;
  }
  delay_after_key_ms = s.key_ms;
  delay_after_line_ms = s.line_ms;
  delay_after_output_ms = s.output_ms;
}

static uint32_t last_video_ack_us;  // when process_video() last acknowledged a character
static volatile char video_byte;
static bool loading_file;

MCP23S17 bridge(&SPI, IO_SS, 0);
File root;
const int chipSelect = 4;
// The line being typed, kept in case it's a Nano command (checked at Return). Every typed line goes
// in here, BASIC included, and an Arduino String keeps its largest buffer, so it's reserved once at
// COMMAND_MAX and never grows: a long line used to take the heap the SD library needs to open files
// ("Could not open file", an empty CATALOG). The longest command, "LOAD 12345678.BAS 32767,32767",
// is 29 characters; a longer line can't be a command.
#define COMMAND_MAX 40
String command;
static bool command_too_long;
File myRecFile;
int captureType;
bool firstByte;
int countUp = -32767;
int buttonState = 0;        // current state of the button

static volatile bool video_data_ready;
static volatile bool keyboard_data_sent_ok;

// The video interrupt reads the port expander over SPI, and the MCP23S17 library has no SPI
// transactions. Main-loop access must hold that interrupt off: one landing mid-transfer clears the
// SPI "transfer complete" flag the main loop is waiting on, and the Nano hangs (shown by a test that
// kept the main loop reading the expander).
static void bridge_write_port(uint8_t port, uint8_t val) {
  uint8_t sreg = SREG;
  cli();
  bridge.writePort(port, val);
  SREG = sreg;
}

// rda_rise_synced() uses the port registers directly; these catch a pin change at compile time.
static_assert(VIDEO_RDA == 5, "rda_rise_synced() drives D5 (PORTD5) directly");
static_assert(PHI2_SYNC == 8, "rda_rise_synced() reads D8 (PINB0) directly");

/**
 * Raise RDA (the PIA's CB1, the acknowledgment edge) at a fixed point in the 6502's clock cycle.
 * Needs PHI2 wired to D8 (PHI2_SYNC); without it, RDA is raised unsynced, as upstream did.
 *
 * The Nano's clock is unrelated to the 6502's. Unsynced, the acknowledgment edge sometimes landed
 * on a PIA access while the 6502 sat in its BIT DSP busy loop, and the 6502's next write then made
 * no DA edge, so that character never reached the Nano (about 1 in 5000 characters). Tests timing
 * the edge against PHI2 (1 MHz, rising edges 1000 ns apart):
 *   edge at 406-656 ns after PHI2 rises (around the falling edge) ... no losses
 *   edge at 656-906 ns ............................................... no losses
 *   edge at 906-1156 ns (across the next rising edge) ............... about 6x the unsynced rate
 * So the edge must stay away from PHI2's rising edge. ACK_SYNC_NOPS 2 keeps it 344-406 ns from
 * both rising edges, and because the rising edges are fixed by the clock, PHI2's duty cycle
 * doesn't matter.
 *
 * Timing in Nano clocks (62.5 ns) from PHI2's rising edge: the input synchronizer shows the edge in
 * PINB 0.5 to 1.5 clocks later, the 3-clock wait loop (sbis + rjmp) samples it up to 3 clocks after
 * that, then sbis (2 when skipping) + ACK_SYNC_NOPS + sbi (2): RDA rises 4.5 + N to 8.5 + N
 * clocks after the rising edge.
 *
 * RDA must be low on entry. The first two waits give up after 8 passes of 5 clocks (2.5 us),
 * longer than any PHI2 half cycle (under 1 us at 1 MHz, whatever the duty cycle), so a running
 * clock is always caught. Without the jumper the pull-up holds D8 high, the second wait gives up,
 * and RDA is raised unsynced about 3 us late, about what upstream's digitalWrite() took. The last
 * wait starts right after a falling edge, so it ends within half a cycle while the clock runs.
 * Interrupts are off for at most about 6 us. The timing depends on the exact instructions, which
 * is why this is assembly: C doesn't guarantee instruction counts.
 */
static void rda_rise_synced(void) {
  uint8_t n1 = 8, n2 = 8;  // 8 passes each
  uint8_t sreg = SREG;
  cli();
  asm volatile(
    "1: sbic %[pin], %[bit]  \n\t"  // wait while PHI2 low (must see it high first)
    "   rjmp 2f              \n\t"
    "   dec %[n1]            \n\t"
    "   brne 1b              \n\t"
    "   rjmp 9f              \n\t"
    "2: sbis %[pin], %[bit]  \n\t"  // wait while PHI2 high: the falling edge
    "   rjmp 3f              \n\t"
    "   dec %[n2]            \n\t"
    "   brne 2b              \n\t"
    "   rjmp 9f              \n\t"
    "3: sbis %[pin], %[bit]  \n\t"  // PHI2 low: wait for the rising edge (3-clock loop)
    "   rjmp 3b              \n\t"
    "   .rept " STR(ACK_SYNC_NOPS) " \n\t"
    "   nop                  \n\t"
    "   .endr                \n\t"
    "   sbi %[port], %[rda]  \n\t"
    "9:                      \n\t"
    : [n1] "+r" (n1), [n2] "+r" (n2)
    : [pin] "I" (_SFR_IO_ADDR(PINB)), [bit] "I" (PINB0),
      [port] "I" (_SFR_IO_ADDR(PORTD)), [rda] "I" (PORTD5));
  PORTD |= _BV(PORTD5);  // no-op if already high; raises it if the waits timed out (no PHI2 on D8)
  SREG = sreg;
}

static void on_video_data_ready(void) {
  // A real character keeps DA high until we acknowledge it. DA already low means a false edge
  // (measured: within 12 us of our acknowledgment, 18-30 per LOAD of CHECKERS.BAS); reading the
  // port then would print the last character again.
  if (digitalRead(VIDEO_DA) == LOW) {
    return;
  }
  digitalWrite(VIDEO_RDA, LOW);
  video_byte = bridge.readPort(IO_VIDEO) & 127;
  video_data_ready = true;
}

static void on_keyboard_data_ack(void) {
  keyboard_data_sent_ok = true;
}

/**
 * Recovers a character whose DA edge was missed: the 6502 has written one (DA high) but the
 * interrupt never took it. on_video_data_ready() reads it only if DA is high, and process_video()
 * then sends and acknowledges it as usual. Nothing is acknowledged here, so a character can't be
 * acknowledged before it's sent. Skipped while a character is held (DA is high for that one) and
 * within 100 us of our last acknowledgment (DA may not have fallen yet, and the character just
 * sent would be read again). Used by the idle watchdog in process_video() and the keyboard retry
 * path in send_key().
 *
 * DA reaches PB7 and the Nano through a 10 nF series capacitor (C2), so it holds its level only as
 * long as the capacitor's charge does. Measured on an MC6821P board running for a day: a held
 * character kept DA high (and the 6502 waiting) for over 1 s, longer than the watchdog's idle
 * time, so a missed character still shows as DA high when the watchdog looks.
 *
 * Upstream acknowledged blindly here (RDA low, 100 ms, high), which did nothing useful with nothing
 * pending and let a character arriving meanwhile be overwritten. A test build counted 375 watchdog
 * firings over idle time, typing, LIST, a running program and full and range LOADs, all with DA
 * low: this hasn't been seen to recover anything.
 */
static void recover_missed_video(void) {
  noInterrupts();
  if (!video_data_ready && micros() - last_video_ack_us >= 100) {
    on_video_data_ready();
  }
  interrupts();
}

void setup() {
  pinMode(LED, OUTPUT);
  Serial.begin(38400);
  command.reserve(COMMAND_MAX);
  load_settings();
  // Bridge (and SPI) first: configure_pins() enables the video interrupt, which reads the bridge
  // over SPI. Before SPI.begin() that read waits forever for a transfer that never starts.
  configure_bridge();
  configure_pins();
  //output_status();
  Serial.println(F("\033[f"));
  Serial.print(F("."));

  Serial.print(F("."));
  digitalWrite(VIDEO_RDA, LOW);
  delay(2000);
  rda_rise_synced();
  Serial.println(F("\033[2J"));
  delay(100);
  Serial.println(F("\033[f"));
  loading_file = false;
}

void configure_pins() {
  pinMode(KBD_READY, INPUT);
  pinMode(VIDEO_DA, INPUT);
  pinMode(KBD_STROBE, OUTPUT);
  pinMode(VIDEO_RDA, OUTPUT);
  pinMode(PHI2_SYNC, INPUT_PULLUP);  // pulled high if not wired, so rda_rise_synced() gives up

  // initialize the button pin as a input:
  pinMode(CLRSCR, INPUT);

  /* Test the use of interrupts for communication with the PIA */
  attachInterrupt(digitalPinToInterrupt(KBD_READY), on_keyboard_data_ack, FALLING);
  attachInterrupt(digitalPinToInterrupt(VIDEO_DA), on_video_data_ready, RISING);
  SPI.usingInterrupt(digitalPinToInterrupt(VIDEO_DA));  // SD library transfers hold it off too
}

void configure_bridge() {
  bridge.begin();

  /* Configure video section
  for (int i = IO_VIDEO_D0; i <= IO_VIDEO_D6; i++) {
    bridge.pinMode(i, INPUT);
  }*/
  bridge.pinMode(7, INPUT_PULLUP);

  /* Configure keyboard section */
  for (int i = 8; i <= 15; i++) {
    bridge.pinMode(i, OUTPUT);
  }
}

void show_directory() {
  int numTabs = 0;
  Serial.println(F(" "));
  root = SD.open("/");
  printDirectory(root, 0);
  root.close();
}

String formatFilename(File entry) {
  char s[80] = "";  // stays empty for files that are neither .BIN nor .BAS (was uninitialized)
  char n[70];
  String tmp;
  int fileLen;

  tmp = entry.name();
  tmp.toUpperCase();
  tmp.toCharArray(n, tmp.length()+1);
  fileLen = entry.size()/1000;
  if (fileLen == 0)
    fileLen = 1;
  if (tmp.endsWith("BIN")) {
    sprintf(s, "B  %03d  %s", fileLen, n);
  } else if (tmp.endsWith("BAS")) {
    sprintf(s, "I  %03d  %s", fileLen, n);
  }

  //remove files that begin with "." (in case this card was inserted into a Mac)
  if (n[0] == '.' || n[0] == '_')
    s[0] = '\0';
  return String(s);
}

void printDirectory(File dir, int numTabs) {
  int numFiles = 0;
  int nextPause = 18;  // pause after every 18 listed files
  String fName;

  while (true) {

    File entry =  dir.openNextFile();
    if (! entry) {
      // no more files
      dir.rewindDirectory();
      break;
    }
    for (uint8_t i = 0; i < numTabs; i++) {
      Serial.print('\t');
    }
    if (!entry.isDirectory()) {
      fName = formatFilename(entry);
      if (fName.charAt(0) == 'B' || fName.charAt(0) == 'I')
      {
        Serial.println(fName);
        numFiles++;
      }
    }
    entry.close();

    //pause for long listings
    // This runs once per directory entry, but numFiles only counts the files that were listed.
    // Upstream paused whenever numFiles was a multiple of 18, so after the 18th file every
    // unlisted entry (directories, Mac "._" files, other extensions) paused again.
    if (numFiles >= nextPause) {
      nextPause += 18;
      Serial.println(F("Press any key..."));
      Serial.flush();
      while(!Serial.available()) {
      }
      int c = Serial.read();
      Serial.flush();
    }
  }
}

void print_hex(byte value) {
  print_hex(value, true);
}

void print_hex(byte value, bool newline) {
  if (value <= 0xF) {
    Serial.print(F("0x0"));
  } else {
    Serial.print(F("0x"));
  }

  if (newline) Serial.println(value, HEX);
  else Serial.print(value, HEX);
}

void serial_receive() {
  if (Serial.available() > 0) {
    int c = Serial.read();
    pia_send(c);
  }
}

// Types s and a Return. (Upstream looped with for (auto x : "...") over the array, which also sent
// the string's terminating NUL as a key.)
void send_line(const char *s) {
  for (; *s; s++) {
    send_key(*s);
    process_video();
  }
  send_key(13);
  process_video();
}

// Reads a LOAD line number or a delay: digits only, 0-32767. An empty t gives if_empty. out is
// changed only on success.
static bool parse_number(const String &t, int if_empty, int &out) {
  if (t.length() == 0) {
    out = if_empty;
    return true;
  }
  if (t.length() > 5) {
    return false;
  }
  long v = 0;
  for (unsigned int i = 0; i < t.length(); i++) {
    char d = t.charAt(i);
    if (d < '0' || d > '9') {
      return false;
    }
    v = v * 10 + (d - '0');
  }
  if (v > 32767) {
    return false;
  }
  out = v;
  return true;
}

// LOAD's first step, run before anything is sent to the 6502: starts the SD card and opens the file,
// and prints what went wrong or which lines will be loaded. Nothing from the 6502 is in flight yet,
// so each message gets a line of its own (upstream printed them after the command's rubouts and
// Return, in the middle of BASIC's echo and prompt). Returns the open file, or a closed one on
// failure.
File open_for_load(String filename, int start_line, int end_line) {
  if (!SD.begin(chipSelect)) {
    Serial.println(F("initialize SD card failed"));
    return File();
  }
  if (!SD.exists(filename)) {
    Serial.println(F("File does not exist."));
    return File();
  }
  // Check the open before using myFile.name(): upstream checked after, and on a failed open the
  // strlwr() in load_file() wrote through a bad pointer into low memory (the AVR's registers).
  File myFile = SD.open(filename);
  if (!myFile) {
    Serial.println(F("Could not open file ..."));
    return File();
  }
  if (start_line != -1) {
    Serial.print(F("Loading lines "));
    Serial.print(start_line);
    Serial.print(F(" to "));
    Serial.println(end_line);
  }
  return myFile;
}

// Sends a file opened by open_for_load(), all of it or lines start_line to end_line, then closes it.
void load_file(File &myFile, int start_line, int end_line) {
  loading_file = true;

  //switch to BASIC or Wozmon based on the file extension
  // No pause afterward (upstream waited 500 ms with a plain delay()): the file's first key waits
  // until BASIC or the monitor has started and reads it.
  // The extension is compared without changing the name: upstream lowercased the name's last 4
  // characters in place, which for a name shorter than 4 wrote before the start of it.
  const char *name = myFile.name();
  int len = strlen(name);
  const char *ext = name + (len >= 4 ? len - 4 : len);  // last 4 characters ("" if shorter)
  // A full .BAS load replaces the program in memory, like LOAD in Applesoft or GW-BASIC: E000R
  // starts BASIC from the monitor (at the BASIC prompt it's only a SYNTAX ERR), then SCR erases the
  // program, as NEW would. Upstream sent only E000R, so a load from the BASIC prompt merged the file
  // into the program already there unless the file began with its own SCR (most don't). SCR can't
  // go first: the monitor would take its C as an address and R as "run".
  // A .BAS range selects by BASIC line number and adds those lines to the program in memory, like
  // GW-BASIC's MERGE: E2B3R re-enters BASIC from the monitor keeping the program (at the BASIC
  // prompt it's a SYNTAX ERR, and the program stays). Upstream used E000R and counted lines of the
  // file, so a range could also send the file's SCR. Lines without a number are skipped.
  bool by_number = false;
  if (strcasecmp(ext, ".bas") == 0) {
    by_number = (start_line != -1);
    if (by_number) {
      send_line("E2B3R");
    } else {
      send_line("E000R");
      send_line("SCR");
    }
  } else if (strcasecmp(ext, ".bin") == 0) {
    send_line("CALL -151");
  }

  // by_number: the line number at the start of each line is held back until it's complete, then
  // sent with the rest of the line if it's in the range.
  bool line_start = true;  // still reading the line's number
  bool sending = false;    // this line is in the range
  char digits[6];
  uint8_t digit_count = 0;
  long number = 0;

  int line_number = 1;
  char last = 0;
  char last_sent = 13;  // a Return before anything is sent: an empty load needs no final Return
  // One Return per line ending, whether CR, LF, CRLF or LFCR: upstream sent a Return for each CR
  // and each LF, so CRLF files gave an empty prompt after every line, and BASIC stopped a program
  // the file RUNs ("STOPPED AT n") when it saw the second one as a key press.
  char pair_end = 0;  // the LF or CR that would complete a CR/LF pair just started
  while (myFile.available()) {
    char ch = myFile.read();
    if (ch == pair_end) {
      pair_end = 0;
      continue;
    }
    pair_end = (ch == 13) ? 10 : (ch == 10) ? 13 : 0;

    if (by_number) {
      bool line_end = (ch == 13 || ch == 10);
      if (line_start) {
        if (ch == ' ' && digit_count == 0) {
          continue;  // spaces before the number
        }
        if (ch >= '0' && ch <= '9' && digit_count < sizeof(digits)) {
          digits[digit_count++] = ch;
          number = number * 10 + (ch - '0');
          continue;
        }
        sending = (digit_count > 0 && number >= start_line && number <= end_line);
        for (uint8_t i = 0; sending && i < digit_count; i++) {
          send_key(digits[i]);
          process_video();
        }
        line_start = false;
        digit_count = 0;
        number = 0;
      }
      if (line_end) {
        if (sending) {
          send_key(13);
          process_video();
        }
        line_start = true;
        sending = false;
      } else if (sending) {
        send_key(ch);
        process_video();
      }
      continue;
    }

    if (last == 10 || last == 13 && (ch != 10 && ch != 13)) {
      line_number++;
    }
    if (ch == 10) ch = 13;

    if (start_line == -1) {
      // We are transmitting all lines ...
      send_key(ch);
      process_video();
      last_sent = ch;
    }
    else if (line_number >= start_line && line_number <= end_line) {
      // We are transmitting only selected lines ...
      send_key(ch);
      process_video();
      last_sent = ch;
    }
    last = ch;
  }
  if (last_sent != 13) {
    // The last line sent had no line ending (the file's last line, e.g. STARTR8K.BAS): enter it.
    // Upstream's extra Return after the file used to do this.
    send_key(13);
    process_video();
  }
  if (by_number && (sending || line_start && digit_count > 0)) {
    // The file's last line had no line ending: finish it like the others.
    sending = sending || (number >= start_line && number <= end_line);
    for (uint8_t i = 0; sending && line_start && i < digit_count; i++) {
      send_key(digits[i]);
      process_video();
    }
    if (sending) {
      send_key(13);
      process_video();
    }
  }
  myFile.rewindDirectory();
  myFile.close();
  loading_file = false;
}

String getValue(String data, char separator, int index)
{
  int found = 0;
  int strIndex[] = {0, -1};
  int maxIndex = data.length()-1;

  for(int i=0; i<=maxIndex && found<=index; i++){
    if(data.charAt(i)==separator || i==maxIndex){
        found++;
        strIndex[0] = strIndex[1]+1;
        strIndex[1] = (i == maxIndex) ? i+1 : i;
    }
  }

  return found>index ? data.substring(strIndex[0], strIndex[1]) : "";
}

// Handles "<name>" (show the value) and "<name> <ms>" (set and save it). Returns false if cmd isn't
// this command. The value must be 0-32767 digits only; anything else leaves it unchanged, since a
// negative wait would stall for about 49 days.
static bool delay_command(const String &cmd, const char *name, int &value) {
  int len = strlen(name);
  if (!cmd.startsWith(name) || (cmd.length() > (unsigned)len && cmd.charAt(len) != ' ')) {
    return false;
  }
  Serial.print(F("\n\r"));
  Serial.print(name);
  if (cmd.length() == (unsigned)len) {
    Serial.print(F(" IS "));
    Serial.println(value);
    return true;
  }
  String arg = cmd.substring(len + 1);
  arg.trim();
  if (arg.length() > 0 && parse_number(arg, 0, value)) {
    save_settings();
    Serial.print(F(" CHANGED TO "));
    Serial.println(value);
  } else {
    Serial.print(F(": BAD VALUE, STILL "));
    Serial.println(value);
  }
  return true;
}

void pia_send(int c) {
  char ch;

  c = map_to_ascii(c);

  /* Output the actual keys as long as it's supported */
  if (c < 96) {
    if (c == 13) {
      int cmdLen = command.length();
      //Serial.println("\rCommand: " + command);
      if (cmdLen > 6 && !command_too_long) {   //if it's short, we don't need to parse it.
        command.trim();
        if (command == "CATALOG") {
          if (!SD.begin(chipSelect))
            Serial.println(F("initialize SD card failed"));
          else
            show_directory();
          //send_key(27);
          for (int i = 0; i < cmdLen; i++) {
            send_key(95);
          }
          c = 13;
        } else if (command.startsWith("LOAD ", 0)) {
          Serial.println(F(""));
          String filename = command.substring(5);
          filename.trim();  // extra spaces after LOAD made the name empty ("Bad line range.")
          int start_line = -1, end_line = -1;
          File myFile;
          if (filename) {
            // The range works like Applesoft's LIST: "n" is line n alone, "n,m" lines n to m (none
            // if m < n), "n," n to the end, ",m" the start to m. Upstream read it with toInt(), so a
            // malformed range ("A,B") became "no range" and loaded the whole file; it's refused now.
            // Upstream also turned an end at or before the start into start + 10.
            bool range_ok = true;
            int pos = filename.indexOf(' ');
            if (pos != -1) {
              String s = filename.substring(pos + 1); // start
              filename = filename.substring(0, pos);
              int pos2 = s.indexOf(',');
              if (pos2 == -1) {
                s.trim();
                range_ok = s.length() > 0 && parse_number(s, 0, start_line);
                end_line = start_line;
              } else {
                String e = s.substring(pos2 + 1); // end
                s = s.substring(0, pos2);
                s.trim();
                e.trim();
                range_ok = parse_number(s, 0, start_line) && parse_number(e, 32767, end_line);
              }
            }
            if (range_ok) {
              myFile = open_for_load(filename, start_line, end_line);
            } else {
              Serial.println(F("Bad line range."));
            }
          }
          else {
            Serial.println(F("You must specify a filename."));
          }
          for (int i = 0; i < cmdLen; i++) {
            send_key(95);
          }
          send_key(13);
          if (myFile) {
            load_file(myFile, start_line, end_line);
          }
          // Don't send the typed Return after the file: the one above already ended the command
          // line. Upstream sent it, and a program the file starts (CHESS.BIN's "300R") read it as
          // input.
          c = -1;
        } else if (delay_command(command, "KEYDELAY", delay_after_key_ms) ||
                   delay_command(command, "LINEDELAY", delay_after_line_ms) ||
                   delay_command(command, "OUTDELAY", delay_after_output_ms)) {
          for (int i = 0; i < cmdLen; i++) {
            send_key(95);
          }
          c = 13;
        }
      }
      command = "";  // keeps the reserved buffer
      command_too_long = false;
    } else {
      char ch = c;
      //if this is a rubout character, then delete the last character from our command string
      if (ch == '_') {
        int lastIndex = command.length() - 1;
        if (lastIndex >= 0)
          command.remove(lastIndex);
      } else if (command.length() < COMMAND_MAX)
        command.concat(ch);
      else
        command_too_long = true;  // not a command; ignored until Return (the keys still go out)
    }

    if (c >= 0) send_key(c);
  }
}

/*
   Transmit character

   @note    This function will return 1 if an acknowledgement is not received
            within the specified time.

   @return  0 on success
            1 on failure
*/
int resend_key(int c) {
  /* Make sure STROBE signal is off */
  digitalWrite(KBD_STROBE, LOW);

  delayMicroseconds(750);
  // Clear the "key read" flag right before the strobe, so only a read of this key can set it.
  // Keys sent outside LOAD don't wait for their read, so the 6502 can read one after the flag was
  // last cleared. That edge then made the next key (the first of a LOAD) look read at once; the
  // 6502 read that key late too, and so on: hundreds of keys per load went out without waiting,
  // and one was lost whenever the 6502 was slow (BASIC storing a line), e.g. 1060 became 060.
  noInterrupts();
  keyboard_data_sent_ok = false;
  interrupts();
  /* Notify PIA that we have sent a new keyboard character */
  digitalWrite(KBD_STROBE, HIGH);

  //we're skipping the rest of this process for now.  It seems to cause more troubles than it solves.
  if (!loading_file) {
    // No acknowledgment here: upstream acknowledged with nothing pending and stalled each
    // keystroke 100 ms. The echo is acknowledged by process_video() like any other output (see
    // the end of send_key()). That stall also paced pasted text (about 10 keys/s); see the delay
    // defaults for pasting now.
    return 0;
  }

  /* Wait for PIA to acknowledge this.
    -> We are waiting for a falling edge on the KBD_READY pin.
    -> Once this occurs the keyboard_data_sent_ok flag will be set in the interrupt
  */
  uint32_t t_send = millis();
  while (!keyboard_data_sent_ok) {
    // Acknowledge output while waiting: the 6502 may be printing (an echo, a prompt, an error)
    // before it reads this key. Upstream had this call commented out for "repeating characters
    // on the video display"; those were false DA edges, now rejected in on_video_data_ready().
    process_video();
    uint32_t t_now = millis();
    if (t_now - t_send >= KBD_SEND_TIMEOUT_MS) {
      Serial.println(F("KBD TIMEOUT"));
      return 1;
    }
  }

  return 0;
}

void delay_while_processing_video(int ms) {
  uint32_t t_start = millis();
  while (1) {
    process_video();
    uint32_t t_now = millis();
    if (t_now - t_start >= (uint32_t)ms) {  // subtraction stays correct when millis() wraps
      break;
    }
  }
}

void send_key(int c) {
  const int max_tries = 3;

  /* Write new character on I/O expander */
  bridge_write_port(IO_KBD, c | 128);

  /*
    Notify 6802 and/or PIA that a new character is waiting to be read, and
    then wait for an acknowledgement.
  */
  int attempt = 1;
  int rc = 1;
  while (rc != 0) {
    rc = resend_key(c);
    if (rc == 0) {
      break; // succeeded
    }
    // KBD_READY is the PIA's CA2: it goes low when the 6502 reads the key and stays low until our
    // next strobe. Low here means the key was read and only that edge was missed; resending it
    // (as upstream did) would type it twice.
    if (digitalRead(KBD_READY) == LOW) {
      break;
    }
    // If we did not receive an acknowledgement that the character
    // was read, try again. Maybe the PIA or 6802 just missed the
    // relevant transition.
    if (attempt++ >= max_tries) {
      Serial.println(F("TOO MANY ATTEMPTS. SKIPPING CHARACTER."));
      break;
    }
    // The 6502 might be stuck waiting to send us a character whose DA edge we missed.
    recover_missed_video();
    delay(100);  // keep upstream's pause between retries (it was inside the old acknowledgment)
  }

  digitalWrite(KBD_STROBE, LOW);
  if (loading_file) {
    // LOAD skips KEYDELAY and LINEDELAY: each key waits for the 6502 to read it, so a key sent
    // while BASIC is still storing a line just waits longer.
  }
  else if (c == 13) {
    // Optional pause after a line (LINEDELAY).
    delay_while_processing_video(delay_after_line_ms);
  }
  else {
    // Process video while waiting: the 6502 can read one more key while its last echo is
    // unacknowledged, but then stalls on the next echo, and a further key overwrites the one it
    // hasn't read. Plain delay() lost keys that way when the firmware sends several in a row
    // (the rubouts after CATALOG and the delay commands).
    delay_while_processing_video(delay_after_key_ms);
  }
}

char map_to_ascii(int c) {
  if (c >= 128) {
    Serial.print(F("Non-printable character: 0x"));
    Serial.println(c, HEX);
  }
  /* Convert ESC key */
  if (c == 203) {
    c = 27;
  }

  /* Ctrl A-Z */
  if (c > 576 && c < 603) {
    c -= 576;
  }

  /* Convert lowercase keys to UPPERCASE */
  if (c > 96 && c < 123) {
    c -= 32;
  }

  /* Convert backspace to underscore */
  if (c == 8) {
    c = 95;
  }

  return c;
}

void send_ascii(char c) {
  switch (c) {
    case 0x0d: Serial.println(); /* Replace CR with CR LF */ break;
    default:
      Serial.print(c);
  }
}

void process_video(void) {
  if (video_data_ready) {
    send_ascii(video_byte);

    // Pace output like the real display, which stored one character per video frame: acknowledge
    // no sooner than OUTDELAY after the previous acknowledgment. The 6502's work between characters
    // (e.g. LIST rebuilding a line) overlaps the wait instead of adding to it. LOAD runs at full
    // speed.
    if (!loading_file) {
      uint32_t wait_us = (uint32_t)delay_after_output_ms * 1000;
      while (micros() - last_video_ack_us < wait_us) {
      }
    }
    // video_data_ready stays set until the character is sent: DA stays high until the
    // acknowledgment, and with the flag clear recover_missed_video() would read the character
    // again. Clear it and acknowledge together, with interrupts off.
    noInterrupts();
    video_data_ready = false;
    rda_rise_synced();
    interrupts();
    last_video_ack_us = micros();
    // Restart the watchdog count on every character. Upstream never reset it, so during long
    // output the watchdog still fired now and then, acknowledging a character before it was sent.
    countUp = -32767;
  }
  else if (!loading_file) {
    countUp++;
    if (countUp == 32767) {
      recover_missed_video();
      countUp = -32767;
    }
  }
}

void loop() {
  // read the pushbutton input pin:
  buttonState = digitalRead(CLRSCR);
  if (buttonState == HIGH) {
    Serial.println(F("\033[2J"));
    delay(100);
    Serial.println(F("\033[f"));
  }
  serial_receive();
  // serial_transmit();
  process_video();
}
