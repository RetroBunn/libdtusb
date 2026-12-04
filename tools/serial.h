/*
 * serial.h - the emulated DECtalk USB's serial mode, on a port (Windows)
 *
 * In serial mode, the unit's USB chip (an EZ-USB, whose 8051 runs
 * DTUEE26.IIC) reads its RS-232 port and passes bytes on to the speech
 * processor, handling some itself; replies go back over the port when the
 * audio they belong to has been heard. See docs/HARDWARE.md, "Serial mode".
 * The port is one end of a virtual null-modem cable, such as a com0com
 * pair; the program that speaks opens the other end.
 *
 * Uses the unit through live.h. All of these are called from one thread.
 */
#ifndef SERIAL_H
#define SERIAL_H

#include <stddef.h>

/* Answer on the port `name` (COM9, CNCB0, ...). 0 if it cannot be opened;
 * see serial_error(). */
int serial_open(const char *name);
/* Stop answering; the port is closed. */
void serial_close(void);
const char *serial_error(void);

/* The unit has just been switched on in serial mode: the 8051 waits half a
 * second, sends "R S 232 mode." and Ctrl-K on to the speech processor (if
 * `announce`), and reads nothing from the port for 0.3 s more. This starts
 * that, without waiting for it. */
void serial_power_on(int announce);

/* Show the traffic in both directions (on stderr). */
void serial_set_verbose(int on);

/* The ports Windows lists (COM8, CNCA0, ...), sorted, up to `max`; returns
 * how many. */
int serial_ports(char names[][64], int max);
/* The other end of the com0com pair `name` is on, if it is a com0com port. */
int serial_peer(const char *name, char *out, size_t cap);

#endif
