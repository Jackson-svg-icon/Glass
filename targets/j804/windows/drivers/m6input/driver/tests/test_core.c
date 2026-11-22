/* SPDX-License-Identifier: MIT */
/*
 * Host tests for m6in_core (cc -std=c11). A small HID 1.11 report-descriptor
 * walker computes each report ID's input/output length from the descriptor
 * itself and checks them against the lengths the packers produce and the
 * MMIO check accepts.
 */
#include <stdio.h>
#include <string.h>

#include "m6in_core.h"
#include "m6in_regs.h"

static int fails;
#define CHECK(c)                                                                 \
	do {                                                                     \
		if (!(c)) {                                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			fails++;                                                 \
		}                                                                \
	} while (0)

struct rinfo {
	unsigned in_bits[256], out_bits[256], feat_bits[256];
	int collections_open, max_depth, app_collections, bad;
	int ids_seen[256];
};

static long sval(const uint8_t *p, int n)
{
	if (n == 1)
		return (int8_t)p[0];
	if (n == 2)
		return (int16_t)(p[0] | p[1] << 8);
	if (n == 4)
		return (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
	return 0;
}

static unsigned long uval(const uint8_t *p, int n)
{
	unsigned long v = 0;
	for (int i = 0; i < n; i++)
		v |= (unsigned long)p[i] << (8 * i);
	return v;
}

static void walk(const uint8_t *d, size_t len, struct rinfo *r)
{
	unsigned rsize = 0, rcount = 0, rid = 0;
	long lmin = 0, lmax = 0;
	int depth = 0;
	memset(r, 0, sizeof(*r));
	for (size_t i = 0; i < len;) {
		uint8_t b = d[i];
		int sz = (b & 3) == 3 ? 4 : (b & 3);
		int type = (b >> 2) & 3, tag = b >> 4;
		if (i + 1 + sz > len) {
			r->bad = 1;
			return;
		}
		const uint8_t *p = d + i + 1;
		if (type == 0) { /* main */
			switch (tag) {
			case 0x8:
				r->in_bits[rid] += rsize * rcount;
				break;
			case 0x9:
				r->out_bits[rid] += rsize * rcount;
				break;
			case 0xB:
				r->feat_bits[rid] += rsize * rcount;
				break;
			case 0xA:
				if (depth == 0 && uval(p, sz) == 1)
					r->app_collections++;
				depth++;
				if (depth > r->max_depth)
					r->max_depth = depth;
				break;
			case 0xC:
				depth--;
				if (depth < 0)
					r->bad = 1;
				break;
			default:
				r->bad = 1;
			}
			if (tag == 0x8 || tag == 0x9 || tag == 0xB) {
				if (rid == 0 || depth == 0)
					r->bad = 1; /* IDs always present, inside a collection */
				if (lmin > lmax)
					r->bad = 1;
			}
		} else if (type == 1) { /* global */
			switch (tag) {
			case 0x1:
				lmin = sval(p, sz);
				break;
			case 0x2:
				lmax = sval(p, sz);
				break;
			case 0x7:
				rsize = (unsigned)uval(p, sz);
				break;
			case 0x8:
				rid = (unsigned)uval(p, sz);
				if (rid == 0 || rid > 255)
					r->bad = 1;
				r->ids_seen[rid & 0xFF]++;
				break;
			case 0x9:
				rcount = (unsigned)uval(p, sz);
				break;
			default:
				break;
			}
		}
		i += 1 + sz;
	}
	r->collections_open = depth;
}

static void test_descriptor(void)
{
	struct rinfo r;
	walk(m6in_report_descriptor, m6in_report_descriptor_len, &r);
	CHECK(!r.bad);
	CHECK(r.collections_open == 0);
	CHECK(r.app_collections == 4);
	/* every input report is whole bytes; length incl. ID byte matches the packers */
	for (unsigned id = 1; id < 256; id++) {
		CHECK(r.in_bits[id] % 8 == 0);
		CHECK(r.out_bits[id] % 8 == 0);
		size_t want = r.in_bits[id] ? r.in_bits[id] / 8 + 1 : 0;
		CHECK(m6in_input_len((uint8_t)id) == want);
		CHECK(r.ids_seen[id] <= 1);
	}
	CHECK(r.in_bits[M6IN_RID_KBD] / 8 + 1 == M6IN_KBD_IN_LEN);
	CHECK(r.out_bits[M6IN_RID_KBD] / 8 + 1 == M6IN_KBD_OUT_LEN);
	CHECK(r.in_bits[M6IN_RID_ABS] / 8 + 1 == M6IN_PTR_LEN);
	CHECK(r.in_bits[M6IN_RID_REL] / 8 + 1 == M6IN_PTR_LEN);
	CHECK(r.in_bits[M6IN_RID_CONSUMER] / 8 + 1 == M6IN_CONSUMER_LEN);
	CHECK(r.out_bits[M6IN_RID_ABS] == 0 && r.feat_bits[M6IN_RID_KBD] == 0);
	/* the design's byte counts (docs/DEVICE.md) */
	CHECK(M6IN_KBD_IN_LEN == 22 && M6IN_KBD_OUT_LEN == 2 && M6IN_PTR_LEN == 8 && M6IN_CONSUMER_LEN == 3);
}

static void test_packers(void)
{
	uint8_t r[64];
	const uint8_t keys[] = { 0x04, 0x9F, 0xE1, 0x02, 0xA0, 0x39 };
	CHECK(m6in_kbd_report(r, 0x01, keys, sizeof(keys)) == 22);
	CHECK(r[0] == 1);
	CHECK(r[1] == (0x01 | 0x02)); /* 0xE1 folds into the modifier byte */
	CHECK(r[2 + 0x04 / 8] & (1 << (0x04 % 8)));
	CHECK(r[2 + 0x9F / 8] & (1 << (0x9F % 8)));
	CHECK(r[2 + 0x39 / 8] & (1 << (0x39 % 8)));
	CHECK(!(r[2] & 0x04)); /* 0x02 (error code) ignored */
	int bits = 0;
	for (int i = 2; i < 22; i++)
		bits += __builtin_popcount(r[i]);
	CHECK(bits == 3); /* 0xA0 is outside the bitmap: ignored */

	CHECK(m6in_abs_report(r, 0xFF, 40000, 32767, -128, 5) == 8);
	CHECK(r[0] == 2 && r[1] == 0x1F && r[2] == 0xFF && r[3] == 0x7F && r[4] == 0xFF && r[5] == 0x7F);
	CHECK((int8_t)r[6] == -127 && r[7] == 5);
	CHECK(m6in_rel_report(r, 1, -32768, 300, 1, -1) == 8);
	CHECK(r[0] == 3 && (int16_t)(r[2] | r[3] << 8) == -32767 && (int16_t)(r[4] | r[5] << 8) == 300);
	CHECK(m6in_consumer_report(r, 0xE9) == 3 && r[0] == 4 && r[1] == 0xE9 && r[2] == 0);
	CHECK(m6in_consumer_report(r, 0x400) == 3 && r[1] == 0 && r[2] == 0);
}

static void test_page_helpers(void)
{
	uint8_t len, id;
	CHECK(m6in_page_ok(M6IN_ID_VALUE, 0x00010000));
	CHECK(m6in_page_ok(M6IN_ID_VALUE, 0x0001FFFF));
	CHECK(!m6in_page_ok(M6IN_ID_VALUE, 0x00020000));
	CHECK(!m6in_page_ok(0, 0x00010000));
	CHECK(memcmp((const char[]){ 'M', '6', 'I', 'N' }, &(uint32_t){ M6IN_ID_VALUE }, 4) == 0);
	CHECK(m6in_report_len_ok(0x0116, &len, &id) && len == 22 && id == 1);
	CHECK(m6in_report_len_ok(0x0208, &len, &id) && len == 8 && id == 2);
	CHECK(m6in_report_len_ok(0x0403, &len, &id));
	CHECK(!m6in_report_len_ok(0x0108, &len, &id)); /* wrong length for ID 1 */
	CHECK(!m6in_report_len_ok(0x0000, &len, &id));
	CHECK(!m6in_report_len_ok(0x1040, &len, &id)); /* PTP ID not in the v1 descriptor */
	CHECK(!m6in_report_len_ok(0x01FF, &len, &id));

	uint32_t w[16];
	const uint8_t b[] = { 1, 2, 3, 4, 5 };
	CHECK(m6in_pack_words(b, 5, w) == 2 && w[0] == 0x04030201 && w[1] == 0x05);

	const uint8_t led_id[] = { 1, 0x02 }, led_bare[] = { 0x03 }, wrong[] = { 2, 1 };
	CHECK(m6in_led_from_output(1, led_id, 2) == 0x02);
	CHECK(m6in_led_from_output(1, led_bare, 1) == 0x03);
	CHECK(m6in_led_from_output(2, led_id, 2) == -1);
	CHECK(m6in_led_from_output(1, wrong, 2) == -1);
	CHECK(m6in_led_from_output(1, NULL, 2) == -1);
}

static void test_swq(void)
{
	static struct m6in_swq q;
	uint8_t r[64], o[64];
	m6in_swq_init(&q);
	CHECK(m6in_swq_pop(&q, o, sizeof(o)) == 0);
	for (int i = 0; i < M6IN_SWQ_DEPTH; i++) {
		r[0] = (uint8_t)i;
		CHECK(m6in_swq_push(&q, r, 3));
	}
	CHECK(!m6in_swq_push(&q, r, 3) && q.dropped == 1);
	CHECK(!m6in_swq_push(&q, r, 0) && q.dropped == 2);
	for (int i = 0; i < M6IN_SWQ_DEPTH; i++) {
		CHECK(m6in_swq_pop(&q, o, sizeof(o)) == 3);
		CHECK(o[0] == i);
	}
	CHECK(m6in_swq_count(&q) == 0);
	/* wrap the 32-bit indices */
	q.head = q.tail = 0xFFFFFFFEu;
	CHECK(m6in_swq_push(&q, r, 1) && m6in_swq_push(&q, r, 1) && m6in_swq_push(&q, r, 1));
	CHECK(m6in_swq_count(&q) == 3);
	CHECK(m6in_swq_pop(&q, o, 0) == 0 && m6in_swq_count(&q) == 2); /* too small: dropped */
}

static void test_selftest(void)
{
	struct m6in_selftest st;
	uint8_t r[64];
	size_t len;
	int caps_down = 0, kbd = 0, abs = 0, rel = 0, released_last = 1;
	m6in_selftest_init(&st, 3);
	for (int t = 0; t < 3 * M6IN_SELFTEST_CYCLE_TICKS + 50; t++) {
		unsigned n = m6in_selftest_step(&st, r, &len);
		CHECK(n <= M6IN_SELFTEST_MAX_PER_STEP);
		if (!n)
			continue;
		CHECK(len == m6in_input_len(r[0]));
		if (r[0] == M6IN_RID_KBD) {
			kbd++;
			int down = r[1] != 0;
			for (int i = 2; i < 22; i++)
				down |= r[i] != 0;
			if (r[2 + 0x39 / 8] & (1 << (0x39 % 8)))
				caps_down++;
			released_last = !down;
		} else if (r[0] == M6IN_RID_ABS) {
			abs++;
			CHECK(r[1] == 0);
		} else if (r[0] == M6IN_RID_REL) {
			rel++;
		}
	}
	CHECK(st.cycles == 3);
	CHECK(caps_down == 3 * M6IN_SELFTEST_CAPS_PER_CYCLE);
	CHECK(abs == 12 && rel == 6 && kbd == 3 * 6); /* per cycle: Caps on/up, Caps off/up, Shift down/up */
	CHECK(released_last); /* never ends with a key held */
	CHECK(st.reports == (uint32_t)(abs + rel + kbd));
	CHECK(m6in_selftest_step(&st, r, &len) == 0); /* stopped */
}

int main(void)
{
	test_descriptor();
	test_packers();
	test_page_helpers();
	test_swq();
	test_selftest();
	if (fails) {
		fprintf(stderr, "%d failure(s)\n", fails);
		return 1;
	}
	printf("m6in_core host tests: ok (descriptor %u bytes)\n", (unsigned)m6in_report_descriptor_len);
	return 0;
}
