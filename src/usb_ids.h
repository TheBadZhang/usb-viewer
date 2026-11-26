/*
 * USB ID names: a small built-in table of common devices, plus an optional
 * full database loaded from usb.ids at runtime.
 *
 * The official usb.ids database is not bundled (it is GPL-licensed); drop a
 * copy next to the executable, in %APPDATA%\usb-viewr, or in the usual system
 * locations and it will be used for every VID/PID.
 */
#ifndef USB_IDS_H
#define USB_IDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool uv_usb_ids_init(void);      /* true when an external usb.ids was loaded */
void uv_usb_ids_shutdown(void);
const char *uv_usb_ids_source(void);

/* NULL when the ID is not in the loaded database or the built-in table. */
const char *uv_usb_vendor_name(uint16_t vid);
const char *uv_usb_product_name(uint16_t vid, uint16_t pid);

#endif
