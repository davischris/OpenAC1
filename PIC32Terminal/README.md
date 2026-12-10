This is a modified firmware for Geoff Graham's ASCII Video Terminal which changes it to use an Apple 1 font with a 40 character width.  

It also includes David Hansel's modification to use a USB keyboard.


## Known limit: receive buffer overflow

The receive buffer (1020 bytes with 36 lines, 9660 with 24; see `ConfigBuffers()` in `src/Video.c`)
has no full check (`IntUart2Handler()` in `src/main.c`) and the terminal sends no XOFF. A continuous
stream at 38400 baud arrives faster than the terminal draws it; when the buffer fills, the write
position catches up with the read position and everything waiting is discarded. The Nano's
OUTDELAY of 1 ms or more avoids it; see `pia_communicator/README.md`.
