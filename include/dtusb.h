/*
 * libdtusb - DECtalk USB hardware emulator
 *
 * Runs the original Access Solutions DECtalk USB speech-module firmware
 * (DTUUSENG.BIN etc.) on an emulated Freescale i.MX1 (ARM920T) and returns
 * the audio the device would send to its codec: 16-bit mono at 11025 Hz.
 *
 * The host talks to the emulated unit exactly like a program talks to the
 * real one over its serial/USB link: it writes DECtalk text and [:commands]
 * and reads replies such as "[:index 5]".
 *
 * Threading: dtusb_write/dtusb_puts/dtusb_stop may be called from any thread
 * while another thread calls dtusb_render. All other calls must not run
 * concurrently with dtusb_render.
 */
#ifndef DTUSB_H
#define DTUSB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(DTUSB_BUILD_DLL)
#define DTUSB_API __declspec(dllexport)
#elif defined(_WIN32) && defined(DTUSB_USE_DLL)
#define DTUSB_API __declspec(dllimport)
#else
#define DTUSB_API
#endif

#define DTUSB_SAMPLE_RATE 11025

typedef struct dtusb dtusb;

/* flags for dtusb_open */
#define DTUSB_SKIP_GREETING  0x01 /* boot silently: discard power-on audio */
#define DTUSB_ANALOG_FILTER  0x02 /* start with the output filter on; see
                                     dtusb_set_output_filter */
#define DTUSB_RAW_DAC        0x04 /* output the exact samples sent to the codec,
                                     ignoring volume (Ctrl-A v) and mute
                                     (Ctrl-A m) settings */

/* language module, determined from the flash slot the image is linked for */
typedef enum {
    DTUSB_LANG_UNKNOWN = 0,
    DTUSB_LANG_US_ENGLISH = 1,
    DTUSB_LANG_UK_ENGLISH = 2,
    DTUSB_LANG_CASTILIAN_SPANISH = 3,
    DTUSB_LANG_LATIN_AMERICAN_SPANISH = 4,
    DTUSB_LANG_FRENCH = 5,
    DTUSB_LANG_GERMAN = 6
} dtusb_language;

/* Called when the device reports reaching an index mark ([:index mark n]).
 * sample_pos is the absolute output sample at which it was reached. */
typedef void (*dtusb_index_fn)(void *user, int index, uint64_t sample_pos);

/* Open an emulated unit and boot it. `firmware_path` is either one speech
 * module (.BIN) or a directory holding several (DTUUSENG.BIN, DTUUKENG.BIN,
 * DTUCSPAN.BIN, DTULSPAN.BIN, DTUFRNCH.BIN, DTUGERMN.BIN). With several
 * modules loaded, the unit's own language commands (Ctrl-A l n) switch
 * between them as on the real hardware.
 * Returns NULL on failure; see dtusb_last_error(). */
DTUSB_API dtusb *dtusb_open(const char *firmware_path, unsigned flags);
DTUSB_API dtusb *dtusb_open_memory(const void *image, size_t size, unsigned flags);

typedef struct dtusb_options {
    unsigned flags;            /* DTUSB_* flags */
    const char *firmware;      /* module file or directory of modules */
    dtusb_language language;   /* module to start; 0 = the unit's saved default
                                  (Ctrl-A ls n), else US English */
    const char *settings_file; /* optional file that keeps the unit's flash
                                  settings (saved default language, user
                                  dictionary) across sessions; created on
                                  first change */
} dtusb_options;
DTUSB_API dtusb *dtusb_open_ex(const dtusb_options *options);

DTUSB_API void dtusb_close(dtusb *d);
DTUSB_API const char *dtusb_last_error(void);

/* Language of the module currently running (changes after Ctrl-A l n). */
DTUSB_API dtusb_language dtusb_get_language(const dtusb *d);
DTUSB_API const char *dtusb_language_name(dtusb_language lang);
/* Nonzero if the module for `lang` is loaded. */
DTUSB_API int dtusb_has_language(const dtusb *d, dtusb_language lang);

/* Host -> device. Raw bytes exactly as they would go over the serial line
 * (delivered at 19200 baud, as the unit's USB chip passes them on). After a
 * language select (Ctrl-A l n) the following bytes are held until the new
 * module has started, as a careful host would do; a unit would otherwise drop
 * them while restarting. */
DTUSB_API void dtusb_write(dtusb *d, const void *data, size_t len);
DTUSB_API void dtusb_puts(dtusb *d, const char *text);
/* Text followed by a clause flush so it is spoken immediately. */
DTUSB_API void dtusb_speak(dtusb *d, const char *text);
/* Stop speaking and discard everything queued. Sends Ctrl-C to the unit,
 * and again 256 samples later, as a single Ctrl-C sometimes misses speech
 * the firmware is just passing on (see docs/HARDWARE.md). Text written after the stop is held until the
 * second Ctrl-C has gone out. */
DTUSB_API void dtusb_stop(dtusb *d);

/* Advance the emulation by exactly `frames` output samples (11025 Hz mono)
 * and store them in `out` (may be NULL to discard). Returns frames. */
DTUSB_API size_t dtusb_render(dtusb *d, int16_t *out, size_t frames);

/* Device -> host bytes (index replies, status, version strings). */
DTUSB_API size_t dtusb_read(dtusb *d, void *buf, size_t max);
DTUSB_API void dtusb_set_index_callback(dtusb *d, dtusb_index_fn fn, void *user);

/* Output filter: when on, the audio is shaped like a real unit's headphone
 * jack (measured: bass shelved down by about 10 dB below 110 Hz, slight lift
 * around 3.5 kHz); when off, it is the DAC samples. Can be switched at any
 * time, from any thread, without clicks. Off unless DTUSB_ANALOG_FILTER. */
DTUSB_API void dtusb_set_output_filter(dtusb *d, int on);
DTUSB_API int dtusb_get_output_filter(const dtusb *d);

/* Nonzero while input is queued or the unit is producing audio. Zero while
 * speech is paused with Ctrl-N. */
DTUSB_API int dtusb_busy(dtusb *d);
/* Bytes written that the unit has not received yet: still queued, or on
 * their way down the 19200-baud link. A bridge that must accept input no
 * faster than the real unit (as its USB chip does) waits for this to reach
 * zero. Must not run concurrently with dtusb_render, like dtusb_busy. */
DTUSB_API size_t dtusb_input_pending(dtusb *d);
/* Total samples rendered since open. */
DTUSB_API uint64_t dtusb_sample_position(const dtusb *d);

#ifdef __cplusplus
}
#endif
#endif
