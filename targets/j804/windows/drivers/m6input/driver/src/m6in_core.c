/* SPDX-License-Identifier: MIT */
/*
 * m6in_core.c: see m6in_core.h. Written from the
 * HID 1.11 specification and the HID Usage Tables. No kernel calls, no libc
 * beyond what a freestanding compiler provides (memcpy/memset come from
 * ntoskrnl in the driver build).
 */
#include "m6in_core.h"
#include "m6in_regs.h"

#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memset(d, c, n) __builtin_memset((d), (c), (n))

/* docs/DEVICE.md, "Reports". Report IDs always present. */
const uint8_t m6in_report_descriptor[] = {
	/* ID 1: keyboard, NKRO bitmap (22 bytes in, 2 bytes out) */
	0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, M6IN_RID_KBD,
	0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
	0x19, 0x00, 0x29, 0x9F, 0x95, 0xA0, 0x81, 0x02,
	0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x95, 0x05, 0x91, 0x02, 0x95, 0x03, 0x91, 0x01,
	0xC0,
	/* ID 2: absolute mouse (8 bytes) */
	0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, M6IN_RID_ABS, 0x09, 0x01, 0xA1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0x05, 0x0C, 0x0A, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06,
	0xC0, 0xC0,
	/* ID 3: relative mouse (8 bytes) */
	0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, M6IN_RID_REL, 0x09, 0x01, 0xA1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0x05, 0x0C, 0x0A, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06,
	0xC0, 0xC0,
	/* ID 4: consumer control (3 bytes), one 16-bit usage, array */
	0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, M6IN_RID_CONSUMER,
	0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
	0xC0,
};
const uint16_t m6in_report_descriptor_len = (uint16_t)sizeof(m6in_report_descriptor);

size_t m6in_kbd_report(uint8_t out[M6IN_KBD_IN_LEN], uint8_t modifiers, const uint8_t *usages, size_t n)
{
	memset(out, 0, M6IN_KBD_IN_LEN);
	out[0] = M6IN_RID_KBD;
	out[1] = modifiers;
	for (size_t i = 0; i < n; i++) {
		uint8_t u = usages[i];
		if (u >= 0xE0 && u <= 0xE7) {
			out[1] |= (uint8_t)(1u << (u - 0xE0));
		} else if (u >= 0x04 && u < M6IN_KBD_BITMAP_USAGES) {
			out[2 + u / 8] |= (uint8_t)(1u << (u % 8));
		}
		/* 0x00..0x03 (no event, error codes) and usages above 0x9F: ignored */
	}
	return M6IN_KBD_IN_LEN;
}

static void put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

size_t m6in_abs_report(uint8_t out[M6IN_PTR_LEN], uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel,
		       int8_t pan)
{
	out[0] = M6IN_RID_ABS;
	out[1] = buttons & 0x1F;
	put16(out + 2, x > 0x7FFF ? 0x7FFF : x);
	put16(out + 4, y > 0x7FFF ? 0x7FFF : y);
	out[6] = (uint8_t)(wheel == -128 ? -127 : wheel);
	out[7] = (uint8_t)(pan == -128 ? -127 : pan);
	return M6IN_PTR_LEN;
}

size_t m6in_rel_report(uint8_t out[M6IN_PTR_LEN], uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel,
		       int8_t pan)
{
	out[0] = M6IN_RID_REL;
	out[1] = buttons & 0x1F;
	put16(out + 2, (uint16_t)(dx == -32768 ? -32767 : dx));
	put16(out + 4, (uint16_t)(dy == -32768 ? -32767 : dy));
	out[6] = (uint8_t)(wheel == -128 ? -127 : wheel);
	out[7] = (uint8_t)(pan == -128 ? -127 : pan);
	return M6IN_PTR_LEN;
}

size_t m6in_consumer_report(uint8_t out[M6IN_CONSUMER_LEN], uint16_t usage)
{
	out[0] = M6IN_RID_CONSUMER;
	put16(out + 1, usage > 0x3FF ? 0 : usage);
	return M6IN_CONSUMER_LEN;
}

size_t m6in_input_len(uint8_t report_id)
{
	switch (report_id) {
	case M6IN_RID_KBD:
		return M6IN_KBD_IN_LEN;
	case M6IN_RID_ABS:
	case M6IN_RID_REL:
		return M6IN_PTR_LEN;
	case M6IN_RID_CONSUMER:
		return M6IN_CONSUMER_LEN;
	default:
		return 0;
	}
}

int m6in_page_ok(uint32_t id, uint32_t version)
{
	return id == M6IN_ID_VALUE && (version >> 16) == M6IN_VERSION_MAJOR;
}

int m6in_report_len_ok(uint32_t reg, uint8_t *len, uint8_t *id)
{
	uint8_t l = (uint8_t)(reg & 0xFF), i = (uint8_t)((reg >> 8) & 0xFF);
	*len = l;
	*id = i;
	if (l == 0 || l > M6IN_MAX_REPORT)
		return 0;
	return m6in_input_len(i) == l;
}

unsigned m6in_pack_words(const uint8_t *buf, size_t len, uint32_t words[M6IN_MAX_REPORT / 4])
{
	unsigned n = 0;
	if (len > M6IN_MAX_REPORT)
		len = M6IN_MAX_REPORT;
	for (size_t i = 0; i < len; i += 4) {
		uint32_t w = 0;
		for (size_t b = 0; b < 4 && i + b < len; b++)
			w |= (uint32_t)buf[i + b] << (8 * b);
		words[n++] = w;
	}
	return n;
}

int m6in_led_from_output(uint8_t report_id, const uint8_t *buf, size_t len)
{
	if (report_id != M6IN_RID_KBD || !buf)
		return -1;
	if (len >= M6IN_KBD_OUT_LEN && buf[0] == M6IN_RID_KBD)
		return buf[1] & 0x1F;
	if (len == 1)
		return buf[0] & 0x1F;
	return -1;
}

void m6in_swq_init(struct m6in_swq *q)
{
	memset(q, 0, sizeof(*q));
}

uint32_t m6in_swq_count(const struct m6in_swq *q)
{
	return q->head - q->tail;
}

int m6in_swq_push(struct m6in_swq *q, const uint8_t *r, size_t len)
{
	if (len == 0 || len > M6IN_MAX_REPORT || m6in_swq_count(q) >= M6IN_SWQ_DEPTH) {
		q->dropped++;
		return 0;
	}
	uint32_t slot = q->head % M6IN_SWQ_DEPTH;
	memcpy(q->data[slot], r, len);
	q->len[slot] = (uint8_t)len;
	q->head++;
	return 1;
}

size_t m6in_swq_pop(struct m6in_swq *q, uint8_t *out, size_t cap)
{
	if (!m6in_swq_count(q))
		return 0;
	uint32_t slot = q->tail % M6IN_SWQ_DEPTH;
	size_t len = q->len[slot];
	if (len > cap)
		len = 0; /* caller's buffer too small: drop it */
	else
		memcpy(out, q->data[slot], len);
	q->tail++;
	return len;
}

void m6in_selftest_init(struct m6in_selftest *st, uint32_t max_cycles)
{
	st->tick = 0;
	st->cycles = 0;
	st->max_cycles = max_cycles;
	st->reports = 0;
}

unsigned m6in_selftest_step(struct m6in_selftest *st, uint8_t out[M6IN_MAX_REPORT], size_t *len)
{
	static const uint16_t corner[4][2] = {
		{ 8192, 8192 }, { 24576, 8192 }, { 24576, 24576 }, { 8192, 24576 },
	};
	static const uint8_t caps = 0x39, none = 0;
	unsigned n = 0;

	*len = 0;
	if (st->cycles >= st->max_cycles)
		return 0;
	switch (st->tick) {
	case 0:
	case 4:
	case 8:
	case 12:
		*len = m6in_abs_report(out, 0, corner[st->tick / 4][0], corner[st->tick / 4][1], 0, 0);
		break;
	case 16:
		*len = m6in_rel_report(out, 0, 200, 0, 0, 0);
		break;
	case 18:
		*len = m6in_rel_report(out, 0, -200, 0, 0, 0);
		break;
	case 20: /* Caps Lock on */
	case 40: /* Caps Lock off */
		*len = m6in_kbd_report(out, 0, &caps, 1);
		break;
	case 21:
	case 41:
	case 61:
		*len = m6in_kbd_report(out, 0, &none, 0);
		break;
	case 60: /* Shift tap */
		*len = m6in_kbd_report(out, 0x02, &none, 0);
		break;
	default:
		break;
	}
	if (*len) {
		n = 1;
		st->reports++;
	}
	if (++st->tick >= M6IN_SELFTEST_CYCLE_TICKS) {
		st->tick = 0;
		st->cycles++;
	}
	return n;
}
