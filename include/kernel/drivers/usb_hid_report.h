/* ============================================================================
 * usb_hid_report.h -- HID report descriptors: where a pointer's fields are
 *
 * A mouse in boot protocol sends three bytes and no wheel. In report protocol
 * it describes its own report; hid_pointer_parse() reads that description and
 * hid_pointer_decode() reads the reports. Mice, tablets and the first contact
 * of a touch screen. Pure: no device access.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

struct hid_field {
    uint16_t bit;               /* offset in the report, after the report ID */
    uint8_t  bits;              /* 0: absent */
    uint8_t  is_signed;
    int32_t  min, max;          /* logical range */
};

struct hid_pointer {
    uint8_t  valid;
    uint8_t  report_id;         /* 0: the device sends no report ID */
    uint8_t  absolute;          /* X and Y are positions, not movements */
    uint8_t  nbuttons;          /* 0 to 3, one bit each from button_bit */
    uint16_t button_bit;
    struct hid_field x, y, wheel;
    uint32_t max_bytes;         /* the longest input report, its ID included */
};

struct hid_pointer_event {
    int32_t x, y;               /* a movement, or a position in 0..32767 */
    int32_t wheel;              /* positive: away from the user */
    uint8_t buttons;            /* MOUSE_BTN_* */
};

/* 1 and *p when the descriptor holds a usable pointer, else 0. */
int hid_pointer_parse(const uint8_t *desc, uint32_t len, struct hid_pointer *p);
/* 1 and *e when `len` bytes hold a whole report of this pointer, else 0. */
int hid_pointer_decode(const struct hid_pointer *p, const uint8_t *r, uint32_t len, struct hid_pointer_event *e);
