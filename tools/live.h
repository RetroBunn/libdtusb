/*
 * live.h - run the emulated unit in real time, for the bridges (Windows)
 *
 * One unit per process. It plays on the sound card (or into a WAV file, or
 * nowhere, paced by the clock), and holds back each reply until the audio
 * it belongs to has been heard, as a real unit sends an index mark when it
 * speaks it.
 *
 * live_write, live_stop, live_reset and live_read may be called from any
 * thread.
 */
#ifndef LIVE_H
#define LIVE_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stddef.h>
#include "../include/dtusb.h"

typedef struct {
    const char *firmware;    /* speech module or folder of them */
    const char *settings;    /* file that keeps the flash settings, or NULL */
    dtusb_language language; /* DTUSB_LANG_UNKNOWN: the unit's saved default */
    int greeting;            /* speak the power-on announcement */
    int analog;              /* emulate the unit's DAC (measured output filter) */
    int sound;               /* play on the sound card */
    const char *wav;         /* write the audio here instead of playing it */
    int verbose;             /* report replies dropped by a stop */
} live_options;

/* Once per process. 0 if the WAV file cannot be created. */
int live_init(const live_options *o);
/* Switch the unit on (it starts as from power-up) or off (its flash
 * settings are saved). 0 if it cannot start; see dtusb_last_error(). */
int live_power(int on);
/* Power off, and finish the WAV file. */
void live_shutdown(void);

/* Language the unit came up in, valid after live_power(1). */
dtusb_language live_language(void);
/* Nonzero while the unit is switched on. */
int live_on(void);
/* Emulating the unit's DAC (the measured output filter), at once (and at
 * the next power-on). */
void live_set_filter(int on);
/* The speech modules the unit runs from the next power-on: a module or a
 * folder of them, as live_options.firmware. */
void live_set_firmware(const char *path);

/* Bytes for the unit, as over its serial link. */
void live_write(const void *p, size_t n);
/* Ctrl-C: dtusb_stop, cut the audio already queued, and drop the replies
 * to speech not yet heard, which a real unit would never have sent. */
void live_stop(void);
/* Restart the unit, as its reset line does (with the power-on greeting). */
void live_reset(void);
/* Replies whose audio has been heard. */
size_t live_read(unsigned char *buf, size_t max);
/* Bytes written that the unit has not received yet, as of the last block
 * of audio rendered (see dtusb_input_pending). */
size_t live_input_pending(void);
/* Set whenever replies have been heard or input has been taken. */
extern HANDLE live_event;

/* timestamped message on stderr */
void live_log(const char *fmt, ...);
/* printable copy of bytes: control and non-ASCII bytes as <xx> */
const char *live_escape(const unsigned char *p, size_t n, char *out, size_t cap);

#endif
