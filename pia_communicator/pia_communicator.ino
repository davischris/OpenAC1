#include <SPI.h>
#include <MCP23S17.h>
#include <SD.h>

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

// How long to delay after sending a character to video terminal (ms)
#define VIDEO_CHARACTER_DELAY 5
// How long to delay after sending a character to the PIA/6802
#define PIA_CHARACTER_DELAY 5
// How long to delay after writing a full line to the PIA/6802
#define PIA_LINE_DELAY 150

static int delay_after_line_ms = PIA_LINE_DELAY;
static volatile char video_byte;
static bool loading_file;

MCP23S17 bridge(&SPI, IO_SS, 0);
File root;
const int chipSelect = 4;
String command;
File firstFile;
File myRecFile;
int captureType;
bool firstByte;
int countUp = -32767;
int buttonState = 0;        // current state of the button

static volatile bool video_data_ready;
static volatile bool keyboard_data_sent_ok;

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
  digitalWrite(VIDEO_RDA, LOW);
  video_byte = bridge.readPort(IO_VIDEO) & 127;
  video_data_ready = true;
}

static void on_keyboard_data_ack(void) {
  keyboard_data_sent_ok = true;
}

/**
 * We signal to the 6802/PIA that we are ready to accept
 * video data by a low-to-high transition on the VIDEO_RDA pin.
 * Used by the idle watchdog in process_video() and the keyboard retry path in send_key().
 */
static void signal_ready_for_video(void) {
  // A character is in hand: acknowledging now would let the 6502 write the next one, and the
  // interrupt would overwrite this one before process_video() sends it.
  if (video_data_ready) return;
  digitalWrite(VIDEO_RDA, LOW);
  delayMicroseconds(20);  // the PIA only needs the edge (this was delay(100))
  rda_rise_synced();
}

void setup() {
  pinMode(LED, OUTPUT);
  Serial.begin(38400);
  configure_pins();
  configure_bridge();
  //output_status();
  Serial.println("\033[f");
  Serial.print(".");

  Serial.print(".");
  digitalWrite(VIDEO_RDA, LOW);
  delay(2000);
  rda_rise_synced();
  Serial.println("\033[2J");
  delay(100);
  Serial.println("\033[f");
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
  Serial.println(" ");
  root = SD.open("/");
  printDirectory(root, 0);
  root.close();
}

String formatFilename(File entry) {
  char s[80];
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
      if (numFiles == 0) {  //we have to do this goofy thing because the catalog will skip the first file after loading a program
        if (firstFile.name() == "")
          firstFile = entry;
        else
          if (firstFile.name() != entry.name()) {
            fName = formatFilename(firstFile);
            if (fName.charAt(0) == 'B' || fName.charAt(0) == 'I')
            {
              Serial.println(fName);
              numFiles++;
            }
          }
      }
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
      Serial.println("Press any key...");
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
    Serial.print("0x0");
  } else {
    Serial.print("0x");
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

void load_file(String filename, int start_line = -1, int end_line = -1) {
  if (!SD.exists(filename)) {
    Serial.println("File does not exist.");
    return;
  }
  loading_file = true;
  
  File myFile = SD.open(filename);

  //switch to BASIC or Wozmon based on the file extension
  int len = strlen(myFile.name());
  if (strstr(strlwr(myFile.name() + (len - 4)), ".bas"))
  {
    for(auto x : "E000R")
    {
      send_key(x);
      process_video();
    }
    send_key(13);
    process_video();
    delay(500);    
  } else if (strstr(strlwr(myFile.name() + (len - 4)), ".bin"))
  {
    for(auto x : "CALL -151")
    {
      send_key(x);
      process_video();
    }
    send_key(13);
    process_video();
    delay(500);    
  }

  if (start_line != -1) {
    if (end_line == -1) {
      // Assume user only wants to load a single line
      end_line = start_line;
    }
    else if (end_line <= start_line) {
      end_line = start_line + 10;
    }
    Serial.print("Loading lines ");
    Serial.print(String(start_line));
    Serial.print(" to ");
    Serial.println(String(end_line));
  }

  if (!myFile) {
    Serial.println("Could not open file ...");
    loading_file = false;
    return;
  }

  int line_number = 1;
  char last;
  while (myFile.available()) {
    char ch = myFile.read();
    if (last == 10 || last == 13 && (ch != 10 && ch != 13)) {
      line_number++;
    }
    if (ch == 10) ch = 13;

    if (start_line == -1) {
      // We are transmitting all lines ...
      send_key(ch);
      process_video();
    }
    else if (line_number >= start_line && line_number <= end_line) {
      // We are transmitting only selected lines ...
      send_key(ch);
      process_video();
    }
    last = ch;
  }
  myFile.rewindDirectory();
  myFile.close();
  loading_file = false;
  if (firstFile.name() != "")              //we have to do this because some goofy thing makes the catalog listing stuck on whatever file was loaded
    bool b = SD.exists(firstFile.name());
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

void pia_send(int c) {
  char ch;

  c = map_to_ascii(c);

  /* Output the actual keys as long as it's supported */
  if (c < 96) {
    if (c == 13) { 
      int cmdLen = command.length();
      //Serial.println("\rCommand: " + command);
      if (cmdLen > 6) {   //if it's short, we don't need to parse it.
        command.trim();
        if (command == "CATALOG") {
          if (!SD.begin(chipSelect))
            Serial.println("initialize SD card failed");
          else
            show_directory();
          //send_key(27);
          for (int i = 0; i < cmdLen; i++) {
            send_key(95);
          }
          c = 13;
        } else if (command.startsWith("LOAD ", 0)) {
          Serial.println("");
          for (int i = 0; i < cmdLen; i++) {
            send_key(95);
          }
          send_key(13);
          if (!SD.begin(chipSelect))
            Serial.println("initialize SD card failed");
          else
          {
            String filename = command.substring(5);
            int start_line = -1, end_line = -1;
            if (filename) {
              int pos = filename.indexOf(' ');
              if (pos != -1) {
                String s = filename.substring(pos + 1); // start
                filename = filename.substring(0, pos);
                int pos2 = s.indexOf(',');
                if (pos2 != -1) {
                  String e = s.substring(pos2 + 1); // end
                  s = s.substring(0, pos2);
                  end_line = e.toInt();
                }
                start_line = s.toInt();
              }
              if (start_line == 0) {
                start_line = -1;
              }
              load_file(filename, start_line, end_line);
            }
            else {
              Serial.println("You must specify a filename.");
            }
          }
        } else if (command.startsWith("TIMEOUT", 0)) {
          if (command.length() == 7) {
            Serial.println("\n\rLINE TIMEOUT VALUE IS " + String(delay_after_line_ms));
          }
          else {
            String timeout = command.substring(8);
            delay_after_line_ms = timeout.toInt();
            Serial.println("\n\rLINE TIMEOUT VALUE CHANGED TO " + String(delay_after_line_ms));
          }
          for (int i = 0; i < cmdLen; i++) {
            send_key(95);
          }
          c = 13;
        }
      }
      command = "";
    } else {
      char ch = c;
      //if this is a rubout character, then delete the last character from our command string
      if (ch == '_') {
        int lastIndex = command.length() - 1;
        if (lastIndex >= 0)
          command.remove(lastIndex);
      } else
        command.concat(ch);
    }

    send_key(c);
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
  /* Notify PIA that we have sent a new keyboard character */
  digitalWrite(KBD_STROBE, HIGH);
  
  //we're skipping the rest of this process for now.  It seems to cause more troubles than it solves.
  if (!loading_file) {
    // No signal_ready_for_video() here: it acknowledged with nothing pending and stalled each
    // keystroke 100 ms. The echo is acknowledged by process_video() like any other output (see
    // the end of send_key()). Without that stall, keys go out about 10 ms apart, so text pasted
    // into the terminal needs a per-character delay there (the stall paced it to about 10 keys/s).
    return 0;
  }

  /* Wait for PIA to acknowledge this.
    -> We are waiting for a falling edge on the KBD_READY pin.
    -> Once this occurs the keyboard_data_sent_ok flag will be set in the interrupt
  */
  uint32_t t_send = millis();
  while (!keyboard_data_sent_ok) {
    // Ensure we process any new video data while waiting ...
    //process_video();  // Remove this line because it was causing repeating characters on the video display
    uint32_t t_now = millis();
    if (t_now - t_send >= KBD_SEND_TIMEOUT_MS) {
      Serial.println("KBD TIMEOUT");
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
  bridge.writePort(IO_KBD, c | 128);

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
    // If we did not receive an acknowledgement that the character
    // was read, try again. Maybe the PIA or 6802 just missed the
    // relevant transition.
    if (attempt++ >= max_tries) {
      Serial.println("TOO MANY ATTEMPTS. SKIPPING CHARACTER.");
      break;
    }
    /** 
     * The 6802 might be stuck in a loop waiting to send us video 
     * data - as it might have missed our last 'ready for video'
     * signal.
     * Just re-signal that we are ready.
     */
    signal_ready_for_video();
    delay(100);  // keep the old pause between retries (it used to be inside signal_ready_for_video)
  }

  keyboard_data_sent_ok = false;
  digitalWrite(KBD_STROBE, LOW);
  if (c == 13) {
    // Use a longer delay after sending a full line - in case
    // the 6802 needs more time to process
    delay_while_processing_video(delay_after_line_ms);
  }
  else {
    // Process video while waiting: the 6502 won't read the next key until its echo of this one
    // is acknowledged. Plain delay() lost keys when the firmware sends several in a row (the
    // rubouts after CATALOG and TIMEOUT).
    delay_while_processing_video(PIA_CHARACTER_DELAY);
  }
}

char map_to_ascii(int c) {
  if (c >= 128) {
    Serial.print("Non-printable character: 0x");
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

    delay(VIDEO_CHARACTER_DELAY);
    // video_data_ready stays set until the character is sent, so signal_ready_for_video() can't
    // acknowledge it early (the 6502 would write the next character over it). Clear it and
    // acknowledge together, with interrupts off.
    noInterrupts();
    video_data_ready = false;
    rda_rise_synced();
    interrupts();
    // Restart the watchdog count on every character. Upstream never reset it, so during long
    // output the watchdog still fired now and then, acknowledging a character before it was sent.
    countUp = -32767;
  } 
  else if (!loading_file) {
    countUp++;
    if (countUp == 32767) {
      signal_ready_for_video();
      countUp = -32767;
    }
  }
}

void loop() {
  // read the pushbutton input pin:
  buttonState = digitalRead(CLRSCR);
  if (buttonState == HIGH) {
    Serial.println("\033[2J");
    delay(100);
    Serial.println("\033[f");
  }
  serial_receive();
  // serial_transmit();
  process_video();
}
