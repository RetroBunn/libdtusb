/*
 * usbip.h - the emulated DECtalk USB as a USB device, over USB/IP (Windows)
 *
 * A USB/IP server with one device, bus ID 1-1, that behaves as the unit's
 * USB chip does in USB mode. A USB/IP client such as usbip-win2 plugs it into
 * Windows, where Access Solutions' own driver and DLLs drive it as they
 * would the real unit. Uses the unit through live.h.
 */
#ifndef USBIP_H
#define USBIP_H

#define USBIP_BUSID "1-1"

/* Serve the unit on addr:port (127.0.0.1 and 3240, the USB/IP port, for
 * this computer only). 0 if it cannot; see usbip_error(). */
int usbip_start(const char *addr, int port);
/* Stop serving; a client attached is unplugged first. */
void usbip_stop(void);
const char *usbip_error(void);
/* Nonzero while a client has the unit plugged in. */
int usbip_attached(void);
/* Show every transfer (on stderr). */
void usbip_set_verbose(int on);

#endif
