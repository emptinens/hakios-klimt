/*
 * What mtu3.c says over the cable, apart from the registers it says it through: the descriptors of a USB Ethernet adapter
 * (CDC-ECM), the answers to the requests for them, and the DHCP answer that gives the computer its address. Plain C on
 * byte buffers: workbench/mtu3_proto_test.c runs it on a PC.
 */
#ifndef HAKIOS_MTU3_PROTO_H
#define HAKIOS_MTU3_PROTO_H

#define USB_UNIT                2               /* en2 */
#define USB_PHONE_MAC           { 0x02, 0x48, 0x4b, 0x4c, 0x4d, 0x02 }
#define USB_HOST_MAC_TEXT       "02484B4C4D01"  /* the computer's end, as the descriptor has it */
#define USB_PHONE_IP            192, 168, 77, 2
#define USB_PHONE_IP_TEXT       "192.168.77.2"
#define USB_HOST_IP             192, 168, 77, 1
#define USB_HOST_IP_TEXT        "192.168.77.1"

static const uint8_t usb_device[18] = {
	18, 1, 0x00, 0x02,              /* USB 2.0 */
	0x02, 0, 0, 64,                 /* a communications device; endpoint 0 takes 64 bytes */
	0x09, 0x12, 0x01, 0x00,         /* 1209:0001, pid.codes' number for tests */
	0x00, 0x01, 1, 2, 0, 1,         /* manufacturer, product; no serial number; one configuration */
};

static const uint8_t usb_qualifier[10] = { 10, 6, 0x00, 0x02, 0x02, 0, 0, 64, 1, 0 };

#define USB_CONFIGURATION_LENGTH 66
static const uint8_t usb_configuration[USB_CONFIGURATION_LENGTH] = {
	9, 2, USB_CONFIGURATION_LENGTH, 0, 2, 1, 0, 0xc0, 50,   /* two interfaces, self-powered, 100 mA */
	9, 4, 0, 0, 0, 0x02, 0x06, 0x00, 0,                     /* 0: Ethernet control, no endpoint */
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,                                    /* it and interface 1 belong together */
	13, 0x24, 0x0f, 3, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,     /* the MAC address is string 3; frames of 1514 bytes */
	9, 4, 1, 0, 0, 0x0a, 0, 0, 0,                           /* 1: the data, switched off ... */
	9, 4, 1, 1, 2, 0x0a, 0, 0, 0,                           /* ... and on */
	7, 5, 0x81, 2, 0x00, 0x02, 0,
};
static const uint8_t usb_endpoint_out[7] = { 7, 5, 0x01, 2, 0x00, 0x02, 0 };
#define USB_CONFIGURATION_TOTAL (USB_CONFIGURATION_LENGTH + 7)

static size_t
usb_string(unsigned which, uint8_t *to)
{
	static const char *const strings[] = { NULL, "hakios", "iOS on klimt", USB_HOST_MAC_TEXT };
	size_t length = 2;

	if (which == 0) {
		to[0] = 4;
		to[1] = 3;
		to[2] = 0x09;           /* English */
		to[3] = 0x04;
		return 4;
	}
	if (which >= sizeof(strings) / sizeof(strings[0])) {
		return 0;
	}
	for (const char *s = strings[which]; *s != 0; s++) {
		to[length++] = (uint8_t)*s;
		to[length++] = 0;
	}
	to[0] = (uint8_t)length;
	to[1] = 3;
	return length;
}

/* The answer to the request `r` (8 bytes, data to the computer): its length, or 0 for none */
static size_t
usb_answer(const uint8_t *r, uint8_t configuration, uint8_t alternate, uint8_t *to, size_t room)
{
	if (room < 256) {
		return 0;
	}
	switch (r[0] << 8 | r[1]) {
	case 0x8006:                    /* GET_DESCRIPTOR */
		switch (r[3]) {
		case 1:
			memcpy(to, usb_device, sizeof(usb_device));
			return sizeof(usb_device);
		case 2:
		case 7:                 /* (the same at the other speed: nobody uses it there) */
			if (r[2] != 0) {
				return 0;
			}
			memcpy(to, usb_configuration, USB_CONFIGURATION_LENGTH);
			memcpy(to + USB_CONFIGURATION_LENGTH, usb_endpoint_out, sizeof(usb_endpoint_out));
			to[1] = r[3];
			to[2] = USB_CONFIGURATION_TOTAL;
			return USB_CONFIGURATION_TOTAL;
		case 3:
			return usb_string(r[2], to);
		case 6:
			memcpy(to, usb_qualifier, sizeof(usb_qualifier));
			return sizeof(usb_qualifier);
		default:
			return 0;
		}
	case 0x8008:                    /* GET_CONFIGURATION */
		to[0] = configuration;
		return 1;
	case 0x810a:                    /* GET_INTERFACE */
		to[0] = r[4] == 1 ? alternate : 0;
		return 1;
	case 0x8000:                    /* GET_STATUS: self-powered; nothing halted */
		to[0] = 1;
		to[1] = 0;
		return 2;
	case 0x8100:
	case 0x8200:
		to[0] = to[1] = 0;
		return 2;
	default:
		return 0;
	}
}

/* ---- DHCP: the one address there is, to the one computer ------------------------------------------------- */

#define ETHER                   14U
#define DHCP_AT                 (ETHER + 20U + 8U)
#define DHCP_OPTIONS            (DHCP_AT + 240U)

static bool
usb_is_dhcp(const uint8_t *f, size_t length)
{
	return length > DHCP_OPTIONS && f[12] == 0x08 && f[13] == 0x00 && f[14] == 0x45 && f[ETHER + 9] == 17 &&
	       f[ETHER + 22] == 0 && f[ETHER + 23] == 67 && f[DHCP_AT] == 1 && f[DHCP_AT + 236] == 0x63 && f[DHCP_AT + 237] == 0x82 &&
	       f[DHCP_AT + 238] == 0x53 && f[DHCP_AT + 239] == 0x63;
}

static size_t
usb_dhcp_answer(const uint8_t *f, size_t length, uint8_t *to, size_t room)
{
	static const uint8_t phone_mac[6] = USB_PHONE_MAC, phone[4] = { USB_PHONE_IP }, host[4] = { USB_HOST_IP };
	uint8_t kind = 0, *d = to + DHCP_AT, *o;
	uint32_t sum = 0;
	size_t total;

	for (size_t at = DHCP_OPTIONS; at + 2 < length && f[at] != 255; at += f[at] == 0 ? 1 : 2U + f[at + 1]) {
		if (f[at] == 53) {
			kind = f[at + 2];
		}
	}
	if ((kind != 1 && kind != 3) || room < DHCP_OPTIONS + 64U) {      /* DISCOVER, REQUEST */
		return 0;
	}
	bzero(to, DHCP_OPTIONS + 64U);
	d[0] = 2;
	d[1] = 1;
	d[2] = 6;
	memcpy(d + 4, f + DHCP_AT + 4, 4);              /* the request's number */
	memcpy(d + 10, f + DHCP_AT + 10, 2);
	memcpy(d + 16, host, 4);
	memcpy(d + 20, phone, 4);
	memcpy(d + 28, f + DHCP_AT + 28, 16);
	memcpy(d + 236, f + DHCP_AT + 236, 4);
	o = d + 240;
	*o++ = 53; *o++ = 1; *o++ = kind == 1 ? 2 : 5;  /* OFFER, ACK */
	*o++ = 54; *o++ = 4; memcpy(o, phone, 4); o += 4;
	*o++ = 51; *o++ = 4; *o++ = 0; *o++ = 1; *o++ = 0x51; *o++ = 0x80;      /* for a day */
	*o++ = 1; *o++ = 4; *o++ = 255; *o++ = 255; *o++ = 255; *o++ = 0;       /* (no router and no DNS: the computer's own stay) */
	*o++ = 255;
	total = DHCP_OPTIONS + 64U;
	memset(to, 0xff, 6);
	memcpy(to + 6, phone_mac, 6);
	to[12] = 0x08;
	to[14] = 0x45;
	to[16] = (uint8_t)((total - ETHER) >> 8);
	to[17] = (uint8_t)(total - ETHER);
	to[22] = 64;
	to[23] = 17;
	memcpy(to + 26, phone, 4);
	memset(to + 30, 0xff, 4);
	for (unsigned i = 14; i < 34; i += 2) {
		sum += (uint32_t)(to[i] << 8 | to[i + 1]);
	}
	sum = (sum & 0xffff) + (sum >> 16);
	sum += sum >> 16;
	to[24] = (uint8_t)(~sum >> 8);
	to[25] = (uint8_t)~sum;
	to[35] = 67;
	to[37] = 68;
	to[38] = (uint8_t)((total - ETHER - 20U) >> 8);
	to[39] = (uint8_t)(total - ETHER - 20U);        /* (no UDP checksum: IPv4 allows none) */
	return total;
}

#endif /* HAKIOS_MTU3_PROTO_H */
