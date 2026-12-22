/*
 * A test of drivers/board/mtu3_proto.h on a PC: the descriptors add up as a host adds them up, and a DHCP question gets an
 * answer that is a well-formed frame.
 *   cc -Wall -Wextra -o /tmp/t workbench/mtu3_proto_test.c && /tmp/t
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "../drivers/board/mtu3_proto.h"

static size_t
ask(uint8_t type, uint8_t request, uint8_t low, uint8_t high, uint8_t *to)
{
	const uint8_t r[8] = { type, request, low, high, 0, 0, 0xff, 0 };

	return usb_answer(r, 1, 1, to, 256);
}

int
main(void)
{
	uint8_t b[256], question[342] = { 0 }, answer[1600];
	unsigned interfaces = 0, endpoints = 0, expected = 0;
	size_t length, at, i;
	uint32_t sum = 0;

	assert(ask(0x80, 6, 0, 1, b) == 18 && b[0] == 18 && b[1] == 1);
	length = ask(0x80, 6, 0, 2, b);
	assert(length == (size_t)(b[2] | b[3] << 8));
	for (at = 0; at < length; at += b[at]) {
		assert(b[at] >= 2 && at + b[at] <= length);
		if (b[at + 1] == 4) {
			assert(expected == 0);
			interfaces |= 1U << b[at + 2];
			expected = b[at + 4];
		} else if (b[at + 1] == 5) {
			assert(b[at] == 7 && expected-- > 0 && (b[at + 4] | b[at + 5] << 8) == 512);
			endpoints++;
		}
	}
	assert(at == length && interfaces == 3 && endpoints == 2 && expected == 0 && b[4] == 2);
	assert(ask(0x80, 6, 3, 3, b) == 26 && b[2] == '0' && b[4] == '2');
	for (i = 0; i < 4; i++) {
		length = ask(0x80, 6, (uint8_t)i, 3, b);
		assert(length == b[0] && b[1] == 3);
	}
	assert(ask(0x80, 6, 4, 3, b) == 0 && ask(0x80, 6, 0, 15, b) == 0);

	/* DISCOVER */
	memset(question, 0xff, 6);
	question[12] = 8;
	question[14] = 0x45;
	question[23] = 17;
	question[37] = 67;
	question[42] = 1;
	memcpy(question + 46, "\x12\x34\x56\x78", 4);
	memcpy(question + 278, "\x63\x82\x53\x63\x35\x01\x01\xff", 8);
	assert(usb_is_dhcp(question, sizeof(question)));
	length = usb_dhcp_answer(question, sizeof(question), answer, sizeof(answer));
	assert(length == 346 && answer[42] == 2 && memcmp(answer + 46, question + 46, 4) == 0 && answer[284] == 2);
	assert(answer[58] == 192 && answer[61] == 1);
	for (i = 14; i < 34; i += 2) {
		sum += (uint32_t)(answer[i] << 8 | answer[i + 1]);
	}
	assert(((sum & 0xffff) + (sum >> 16)) == 0xffff);
	assert((answer[16] << 8 | answer[17]) == 332 && (answer[38] << 8 | answer[39]) == 312);
	question[284] = 3;
	assert(usb_dhcp_answer(question, sizeof(question), answer, sizeof(answer)) != 0 && answer[284] == 5);
	question[284] = 7;
	assert(usb_dhcp_answer(question, sizeof(question), answer, sizeof(answer)) == 0);
	question[37] = 68;
	assert(!usb_is_dhcp(question, sizeof(question)));
	puts("mtu3_proto: OK");
	return 0;
}
