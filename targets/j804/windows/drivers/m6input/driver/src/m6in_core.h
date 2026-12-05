/* SPDX-License-Identifier: MIT */
/*
 * m6in_core: the pure part of m6input.sys (no kernel calls), host-testable.
 * Report descriptor and report packing (docs/DEVICE.md), report checks
 * for the MMIO window, LED output parsing, a small report ring and the QEMU
 * self-test script (docs/IMAGE.md).
 * Written from the HID 1.11 specification and the HID Usage Tables.
 */
#ifndef M6IN_CORE_H
#define M6IN_CORE_H

#include <stddef.h>
#include <stdint.h>

#define M6IN_RID_KBD 0x01
#define M6IN_RID_ABS 0x02
#define M6IN_RID_REL 0x03
#define M6IN_RID_CONSUMER 0x04

#define M6IN_KBD_IN_LEN 22 /* id + modifiers + 160-bit bitmap (usages 0x00..0x9F) */
#define M6IN_KBD_OUT_LEN 2 /* id + 5 LED bits */
#define M6IN_PTR_LEN 8 /* id + buttons + x16 + y16 + wheel + pan */
#define M6IN_CONSUMER_LEN 3 /* id + 16-bit usage */
#define M6IN_MAX_REPORT 64
#define M6IN_KBD_BITMAP_USAGES 160

#define M6IN_LED_NUM 0x01
#define M6IN_LED_CAPS 0x02
#define M6IN_LED_SCROLL 0x04

#define M6IN_VID 0x1209 /* pid.codes test VID: imitates no vendor */
#define M6IN_PID 0x0001
#define M6IN_VERSION_BCD 0x0100

extern const uint8_t m6in_report_descriptor[];
extern const uint16_t m6in_report_descriptor_len;

/* Report packing. Each returns the report length including the ID byte. */
size_t m6in_kbd_report(uint8_t out[M6IN_KBD_IN_LEN], uint8_t modifiers, const uint8_t *usages, size_t n);
size_t m6in_abs_report(uint8_t out[M6IN_PTR_LEN], uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel,
		       int8_t pan);
size_t m6in_rel_report(uint8_t out[M6IN_PTR_LEN], uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel,
		       int8_t pan);
size_t m6in_consumer_report(uint8_t out[M6IN_CONSUMER_LEN], uint16_t usage);

/* The input-report length the descriptor defines for an ID, 0 if none. */
size_t m6in_input_len(uint8_t report_id);

/* MMIO page helpers (m6in_regs.h). */
int m6in_page_ok(uint32_t id, uint32_t version);
/* REPORT_LEN register -> 1 if (len, id) is a report this descriptor defines. */
int m6in_report_len_ok(uint32_t report_len_reg, uint8_t *len, uint8_t *id);
/* Pack bytes into little-endian 32-bit words for OUT_DATA; returns word count. */
unsigned m6in_pack_words(const uint8_t *buf, size_t len, uint32_t words[M6IN_MAX_REPORT / 4]);

/* Keyboard LED output report -> LED bits, or -1 if not a keyboard output report.
 * Accepts the ID-prefixed form (buf[0] == 1) and the bare one-byte form. */
int m6in_led_from_output(uint8_t report_id, const uint8_t *buf, size_t len);

/* Small single-producer ring of reports (self-test source). Caller locks. */
#define M6IN_SWQ_DEPTH 32
struct m6in_swq {
	uint8_t len[M6IN_SWQ_DEPTH];
	uint8_t data[M6IN_SWQ_DEPTH][M6IN_MAX_REPORT];
	uint32_t head, tail, dropped;
};
void m6in_swq_init(struct m6in_swq *q);
int m6in_swq_push(struct m6in_swq *q, const uint8_t *r, size_t len); /* 0 = dropped */
size_t m6in_swq_pop(struct m6in_swq *q, uint8_t *out, size_t cap); /* 0 = empty */
uint32_t m6in_swq_count(const struct m6in_swq *q);

/*
 * Self-test script for QEMU (no MMIO): one step per 50 ms tick, a 4 s cycle:
 * the absolute pointer visits four corners of a square, a relative nudge
 * right and back, Caps Lock pressed and released twice (on, then off, so
 * kbdhid sends two LED output reports per cycle), and a Shift tap.
 * Stops after max_cycles cycles. Returns the number of reports written
 * (0..M6IN_SELFTEST_MAX_PER_STEP).
 */
#define M6IN_SELFTEST_TICK_MS 50
#define M6IN_SELFTEST_CYCLE_TICKS 80
#define M6IN_SELFTEST_MAX_PER_STEP 1
struct m6in_selftest {
	uint32_t tick; /* within the cycle */
	uint32_t cycles; /* completed cycles */
	uint32_t max_cycles;
	uint32_t reports; /* emitted in total */
};
void m6in_selftest_init(struct m6in_selftest *st, uint32_t max_cycles);
unsigned m6in_selftest_step(struct m6in_selftest *st, uint8_t out[M6IN_MAX_REPORT], size_t *len);
/* Caps Lock presses the script makes per cycle (each toggles the LED). */
#define M6IN_SELFTEST_CAPS_PER_CYCLE 2

#endif
