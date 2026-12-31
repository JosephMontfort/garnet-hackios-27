/*
 * en1: the modem's packets as a network interface Darwin will use.
 *
 * Darwin's own cellular interface (pdp_ip0) is made by its baseband stack, which is not here. What
 * is here is the kernel's Ethernet-looking interface (hakios_net.c) and configd, which treats an
 * Ethernet interface whose link comes up the way it treats a USB Ethernet adapter: it runs DHCP
 * on it, takes the address, the router and the DNS servers it is given, and routes through it.
 * So the modem's IP packets (hakios_ipa.c, QMAP mux 1) are shown as Ethernet frames between two
 * made-up stations, the interface's and "the router's", and this file answers, in the kernel,
 * what the stack asks of the router: ARP for any address (everything is behind the router) and
 * DHCP with the data session's settings (the address and DNS servers the modem got from the
 * network, hakios_mpss.c, QMI WDS). Packets to the router go to the modem; packets from the modem
 * come from the router. IPv6 is not carried (the session is IPv4).
 *
 * The mask and the router given to DHCP are not the modem's: a cellular session is a point-to-point
 * link, and its "gateway" need not be in any subnet with the address, which DHCP cannot express.
 * The interface gets a /24 around its address with the router at its .1 (or .2): any router will
 * do, since every packet goes to the modem anyway. An address that would be a /24's own or its
 * broadcast address (x.y.z.0, x.y.z.255) gets as much shorter a prefix as it takes (cell_mask()).
 */
#include <stdarg.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/kpi_mbuf.h>
#include <sys/systm.h>
#include <sys/board/net.h>
#include <sys/board/ipa.h>

/* Mirror cell: lines to the dual-boot loader log as well as printf() (same as mpss.c / ios-hyper). */
extern void loader_log_putc(char c);

static int cell_say(const char *format, ...) __printflike(1, 2);

static int
cell_say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}
#define printf cell_say

#define CELL_UNIT               1
#define CELL_MUX                1               /* the QMAP mux id the session is bound to (WDS Bind Mux Data Port) */

uint8_t hakios_cell_mux(void);

__attribute__((weak)) uint8_t
hakios_cell_mux(void)
{
	return CELL_MUX;
}

static const uint8_t cell_mac[6] = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0x01 };      /* locally administered: "haki", 1 */
static const uint8_t router_mac[6] = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0xfe };
static const uint8_t router_ll[16] = { 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x00, 0x68, 0x61, 0xff, 0xfe, 0x6b, 0x69, 0xfe };
static const uint8_t all_nodes_mac[6] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
static const uint8_t all_nodes_v6[16] = { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01 };

static LCK_GRP_DECLARE(cell_lock_group, "hakios-cell");
static LCK_MTX_DECLARE(cell_lock, &cell_lock_group);
static struct {
	bool            up;
	uint32_t        address, mask, router, dns1, dns2, mtu;        /* host order; what DHCP gives out */
	uint32_t        modem_mask, modem_gateway;                      /* what the modem said, for the log */
} session;
static struct {
	bool            up;
	uint8_t         addr[16], gw[16], dns1[16], dns2[16];           /* network byte order */
	uint8_t         prefix_len;
	uint32_t        mtu;
} session6;
static struct {
	uint64_t        arp, dhcp, nd, to_modem, from_modem, to_modem_v6, from_modem_v6, dropped_out, dropped_in, not_ip;
} cell_count;
static bool cell_attached;
static uint32_t cell_trace_mode;

static inline uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static inline void
put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}

static uint16_t
checksum(const uint8_t *data, size_t length)
{
	uint32_t sum = 0;

	for (size_t i = 0; i + 1 < length; i += 2) {
		sum += (uint32_t)data[i] << 8 | data[i + 1];
	}
	if (length & 1) {
		sum += (uint32_t)data[length - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

/*
 * The mask en1 is told: a /24 around the address (see the top of the file), or as much shorter as it takes for the
 * address not to be its network's own address or its broadcast address (a carrier's x.y.z.0 or x.y.z.255); /8 at most.
 */
static uint32_t
cell_mask(uint32_t address)
{
	for (unsigned bits = 24; bits >= 8; bits--) {
		uint32_t mask = 0xffffffffu << (32 - bits), host = address & ~mask;

		if (host != 0 && host != ~mask) {
			return mask;
		}
	}
	return 0xffffff00u;
}

/* ---- ARP: the router answers for everything ---------------------------------------------------- */

static bool
arp_answer(const uint8_t *frame, size_t length)
{
	const uint8_t *arp = frame + 14;
	uint8_t reply[42];

	/*
	 * Ethernet/IPv4, a request, not for our own address; and asked from the address the session has, or none (a probe):
	 * a request from an address of an earlier session is not answered, so that a lease of it is not taken as still good
	 */
	if (length < 42 || get32(arp) != 0x00010800 || arp[4] != 6 || arp[5] != 4 || arp[7] != 1 || get32(arp + 24) == session.address ||
	    (get32(arp + 14) != session.address && get32(arp + 14) != 0)) {
		return false;
	}
	memcpy(reply, frame + 6, 6);                    /* to the asker */
	memcpy(reply + 6, router_mac, 6);
	put16(reply + 12, 0x0806);
	put32(reply + 14, 0x00010800);
	reply[18] = 6; reply[19] = 4;
	put16(reply + 20, 2);                           /* a reply */
	memcpy(reply + 22, router_mac, 6);              /* "that address is me" */
	memcpy(reply + 28, arp + 24, 4);
	memcpy(reply + 32, arp + 8, 10);                /* the asker's addresses */
	cell_count.arp++;
	if (cell_trace_mode != 0) {
		printf("cell: ARP: %u.%u.%u.%u is the router\n", arp[24], arp[25], arp[26], arp[27]);
	}
	hakios_net_input_unit(CELL_UNIT, reply, sizeof(reply));
	return true;
}

/* ---- DHCP: the session's settings ---------------------------------------------------------------- */

#define DHCP_DISCOVER           1
#define DHCP_OFFER              2
#define DHCP_REQUEST            3
#define DHCP_ACK                5
#define DHCP_NAK                6

/*
 * Is this a DHCP request (UDP 68 -> 67, to everyone or to the router)? `udp` is set to its UDP header. A packet that is
 * not a whole datagram is not one, whatever its bytes where a port would be; nor is UDP to port 67 of a host beyond the
 * router, which is the modem's to carry like any other packet.
 */
static bool
dhcp_request(const uint8_t *frame, size_t length, const uint8_t **udp)
{
	const uint8_t *ip = frame + 14;
	uint32_t to;
	size_t ihl;

	/* (the flags' "more fragments" and the fragment's offset: both zero) */
	if (length < 14 + 20 + 8 + 240 || (ip[0] >> 4) != 4 || ip[9] != 17 || (ip[6] & 0x3f) != 0 || ip[7] != 0) {
		return false;
	}
	ihl = 4 * (ip[0] & 0xf);
	to = get32(ip + 16);
	if (ihl < 20 || 14 + ihl + 8 + 240 > length || (to != 0xffffffffu && to != session.router)) {
		return false;
	}
	*udp = ip + ihl;
	return ((*udp)[0] << 8 | (*udp)[1]) == 68 && ((*udp)[2] << 8 | (*udp)[3]) == 67;
}

/* The answer to a DHCP request: an offer for a discover, an acknowledgement for a request, with the session's settings. */
static bool
dhcp_answer(const uint8_t *frame, size_t length, const uint8_t *udp)
{
	const uint8_t *request = udp + 8, *end = frame + length, *option;
	uint8_t reply[14 + 20 + 8 + 240 + 64], *ip = reply + 14, *rudp = ip + 20, *bootp = rudp + 8, *o;
	uint32_t type = 0, wanted = 0, kind;
	size_t size;

	if (request[0] != 1 || request[1] != 1 || request[2] != 6 || get32(request + 236) != 0x63825363) {
		return false;
	}
	/* the options: the message type, the address asked for */
	for (option = request + 240; option + 2 <= end && *option != 255; option += option[0] == 0 ? 1 : 2 + option[1]) {
		if (option[0] == 0) {
			continue;
		}
		if (option + 2 + option[1] > end) {
			break;
		}
		if (option[0] == 53 && option[1] == 1) {
			type = option[2];
		} else if (option[0] == 50 && option[1] == 4) {
			wanted = get32(option + 2);
		}
	}
	if (type != DHCP_DISCOVER && type != DHCP_REQUEST) {
		return false;
	}
	kind = type == DHCP_DISCOVER ? DHCP_OFFER : wanted != 0 && wanted != session.address ? DHCP_NAK : DHCP_ACK;
	bzero(reply, sizeof(reply));
	/* BOOTP */
	bootp[0] = 2; bootp[1] = 1; bootp[2] = 6;      /* a reply, Ethernet */
	memcpy(bootp + 4, request + 4, 4);              /* the transaction */
	memcpy(bootp + 10, request + 10, 2);            /* the flags (broadcast) */
	if (kind != DHCP_NAK) {
		put32(bootp + 16, session.address);     /* yiaddr */
		put32(bootp + 20, session.router);      /* siaddr */
	}
	memcpy(bootp + 28, request + 28, 16);           /* the client's hardware address */
	put32(bootp + 236, 0x63825363);
	o = bootp + 240;
	*o++ = 53; *o++ = 1; *o++ = (uint8_t)kind;
	*o++ = 54; *o++ = 4; put32(o, session.router); o += 4;      /* the server: the router */
	if (kind != DHCP_NAK) {
		*o++ = 51; *o++ = 4; put32(o, 86400); o += 4;           /* a day's lease */
		*o++ = 1; *o++ = 4; put32(o, session.mask); o += 4;
		*o++ = 3; *o++ = 4; put32(o, session.router); o += 4;
		if (session.dns1 != 0 || session.dns2 != 0) {
			*o++ = 6; *o++ = (uint8_t)(4 * ((session.dns1 != 0) + (session.dns2 != 0)));
			if (session.dns1 != 0) { put32(o, session.dns1); o += 4; }
			if (session.dns2 != 0) { put32(o, session.dns2); o += 4; }
		}
		if (session.mtu >= 576 && session.mtu <= 1500) {
			*o++ = 26; *o++ = 2; put16(o, session.mtu); o += 2;
		}
	}
	*o++ = 255;
	size = (size_t)(o - bootp);
	if (size < 300) {
		size = 300;                             /* the traditional minimum, padded with zeros */
	}
	/* UDP 67 -> 68, no checksum */
	put16(rudp, 67); put16(rudp + 2, 68); put16(rudp + 4, (uint32_t)(8 + size)); put16(rudp + 6, 0);
	/* IPv4 from the router to everyone */
	ip[0] = 0x45; ip[1] = 0;
	put16(ip + 2, (uint32_t)(20 + 8 + size));
	put16(ip + 4, 0); put16(ip + 6, 0);
	ip[8] = 64; ip[9] = 17;
	put32(ip + 12, session.router);
	put32(ip + 16, 0xffffffff);
	put16(ip + 10, checksum(ip, 20));
	/* Ethernet to the client */
	memcpy(reply, request + 28, 6);
	memcpy(reply + 6, router_mac, 6);
	put16(reply + 12, 0x0800);
	cell_count.dhcp++;
	printf("cell: DHCP %s answered with %s: %u.%u.%u.%u/%u.%u.%u.%u, router %u.%u.%u.%u, DNS %u.%u.%u.%u %u.%u.%u.%u, MTU %u\n",
	    type == DHCP_DISCOVER ? "discover" : "request", kind == DHCP_OFFER ? "an offer" : kind == DHCP_ACK ? "an acknowledgement" : "a refusal",
	    session.address >> 24, (session.address >> 16) & 0xff, (session.address >> 8) & 0xff, session.address & 0xff,
	    session.mask >> 24, (session.mask >> 16) & 0xff, (session.mask >> 8) & 0xff, session.mask & 0xff,
	    session.router >> 24, (session.router >> 16) & 0xff, (session.router >> 8) & 0xff, session.router & 0xff,
	    session.dns1 >> 24, (session.dns1 >> 16) & 0xff, (session.dns1 >> 8) & 0xff, session.dns1 & 0xff,
	    session.dns2 >> 24, (session.dns2 >> 16) & 0xff, (session.dns2 >> 8) & 0xff, session.dns2 & 0xff, session.mtu);
	hakios_net_input_unit(CELL_UNIT, reply, 14 + 20 + 8 + size);
	return true;
}

/* ---- IPv6 Neighbor Discovery (RS->RA, NS->NA) and routed IPv6 ------------------------------------ */

static bool
v6_zero(const uint8_t a[16])
{
	uint8_t o = 0;

	for (unsigned i = 0; i < 16; i++) {
		o |= a[i];
	}
	return o == 0;
}

static bool
v6_link_local(const uint8_t a[16])
{
	return a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}

static void
v6_text(char *to, size_t size, const uint8_t a[16])
{
	snprintf(to, size, "%x:%x:%x:%x:%x:%x:%x:%x",
	    (a[0] << 8) | a[1], (a[2] << 8) | a[3], (a[4] << 8) | a[5], (a[6] << 8) | a[7],
	    (a[8] << 8) | a[9], (a[10] << 8) | a[11], (a[12] << 8) | a[13], (a[14] << 8) | a[15]);
}

static uint16_t
icmpv6_checksum(const uint8_t src[16], const uint8_t dst[16], const uint8_t *icmp, size_t length)
{
	uint32_t sum = 58u; /* Next Header: ICMPv6 */

	for (size_t i = 0; i < 16; i += 2) {
		sum += (uint32_t)src[i] << 8 | src[i + 1];
		sum += (uint32_t)dst[i] << 8 | dst[i + 1];
	}
	sum += (uint32_t)(length >> 16) & 0xffffu;
	sum += (uint32_t)(length & 0xffffu);
	for (size_t i = 0; i + 1 < length; i += 2) {
		sum += (uint32_t)icmp[i] << 8 | icmp[i + 1];
	}
	if (length & 1) {
		sum += (uint32_t)icmp[length - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffffu) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static void
v6_ra_send(const uint8_t *frame)
{
	uint8_t reply[14 + 40 + 16 + 8 + 8 + 32 + 40], *ip = reply + 14, *icmp = ip + 40, *o;
	uint8_t plen = (session6.prefix_len >= 1 && session6.prefix_len <= 64) ? session6.prefix_len : 64;
	uint32_t mtu = (session6.mtu >= 1280 && session6.mtu <= 1500) ? session6.mtu : 1400;
	bool unspec = frame == NULL || v6_zero(frame + 14 + 8);
	const uint8_t *dst_ip = unspec ? all_nodes_v6 : frame + 14 + 8;
	const uint8_t *dst_mac = unspec ? all_nodes_mac : frame + 6;
	uint8_t dns_n = (uint8_t)((!v6_zero(session6.dns1)) + (!v6_zero(session6.dns2)));
	size_t icmp_len;

	bzero(reply, sizeof(reply));
	memcpy(reply, dst_mac, 6);
	memcpy(reply + 6, router_mac, 6);
	put16(reply + 12, 0x86dd);
	/* ICMPv6 Router Advertisement */
	icmp[0] = 134; icmp[1] = 0;
	icmp[4] = 64;                                   /* cur hop limit */
	icmp[5] = 0;                                    /* M=0, O=0 (SLAAC + RDNSS) */
	put16(icmp + 6, 1800);                          /* router lifetime 30 min */
	o = icmp + 16;
	/* Option 1: Source Link-Layer Address */
	o[0] = 1; o[1] = 1; memcpy(o + 2, router_mac, 6); o += 8;
	/* Option 5: MTU */
	o[0] = 5; o[1] = 1; put32(o + 4, mtu); o += 8;
	/* Option 3: Prefix Information (L=0 off-link, A=1 SLAAC for point-to-point cellular) */
	o[0] = 3; o[1] = 4; o[2] = plen; o[3] = 0x40;
	put32(o + 4, 86400);                            /* valid lifetime */
	put32(o + 8, 14400);                            /* preferred lifetime */
	for (unsigned b = 0; b < 16; b++) {
		unsigned rem = plen > b * 8 ? plen - b * 8 : 0;

		o[16 + b] = rem >= 8 ? session6.addr[b] : rem > 0 ? (uint8_t)(session6.addr[b] & (0xffu << (8 - rem))) : 0;
	}
	o += 32;
	/* Option 25: RDNSS (DNSv6) */
	if (dns_n > 0) {
		o[0] = 25; o[1] = (uint8_t)(1 + 2 * dns_n);
		put32(o + 4, 1800);
		o += 8;
		if (!v6_zero(session6.dns1)) { memcpy(o, session6.dns1, 16); o += 16; }
		if (!v6_zero(session6.dns2)) { memcpy(o, session6.dns2, 16); o += 16; }
	}
	icmp_len = (size_t)(o - icmp);
	/* IPv6 header */
	ip[0] = 0x60;
	put16(ip + 4, (uint32_t)icmp_len);
	ip[6] = 58; ip[7] = 255;                        /* ICMPv6, hop limit 255 (RFC 4861) */
	memcpy(ip + 8, router_ll, 16);
	memcpy(ip + 24, dst_ip, 16);
	put16(icmp + 2, icmpv6_checksum(ip + 8, ip + 24, icmp, icmp_len));
	cell_count.nd++;
	if (cell_trace_mode != 0) {
		printf("cell: ND RS -> RA (/%u, MTU %u, %u DNSv6)\n", plen, mtu, dns_n);
	}
	hakios_net_input_unit(CELL_UNIT, reply, 14 + 40 + icmp_len);
}

static void
v6_na_send(const uint8_t *frame, const uint8_t target[16])
{
	uint8_t reply[14 + 40 + 24 + 8], *ip = reply + 14, *icmp = ip + 40, *o;
	bool unspec = v6_zero(frame + 14 + 8);
	const uint8_t *dst_ip = unspec ? all_nodes_v6 : frame + 14 + 8;
	const uint8_t *dst_mac = unspec ? all_nodes_mac : frame + 6;
	const size_t icmp_len = 32;

	bzero(reply, sizeof(reply));
	memcpy(reply, dst_mac, 6);
	memcpy(reply + 6, router_mac, 6);
	put16(reply + 12, 0x86dd);
	icmp[0] = 136; icmp[1] = 0;                     /* Neighbor Advertisement */
	icmp[4] = unspec ? 0xa0 : 0xe0;                 /* R=1, O=1, S=!unspec */
	memcpy(icmp + 8, target, 16);
	o = icmp + 24;
	o[0] = 2; o[1] = 1; memcpy(o + 2, router_mac, 6); /* Target Link-Layer Address */
	ip[0] = 0x60;
	put16(ip + 4, (uint32_t)icmp_len);
	ip[6] = 58; ip[7] = 255;
	memcpy(ip + 8, target, 16);
	memcpy(ip + 24, dst_ip, 16);
	put16(icmp + 2, icmpv6_checksum(ip + 8, ip + 24, icmp, icmp_len));
	cell_count.nd++;
	if (cell_trace_mode != 0) {
		printf("cell: ND NS -> NA\n");
	}
	hakios_net_input_unit(CELL_UNIT, reply, 14 + 40 + icmp_len);
}

static bool
cell_routed_v6(const uint8_t *frame, size_t length)
{
	const uint8_t *ip = frame + 14;

	if (length < 14 + 40 || (ip[0] >> 4) != 6 || memcmp(frame, router_mac, 6) != 0) {
		return false;
	}
	return ip[24] != 0xff && !v6_link_local(ip + 24);
}

static bool
cell_transmit_v6(const uint8_t *frame, size_t length)
{
	const uint8_t *ip = frame + 14;
	uint16_t plen;

	if (length < 14 + 40 || (ip[0] >> 4) != 6) {
		cell_count.dropped_out++;
		return false;
	}
	plen = (uint16_t)(ip[4] << 8 | ip[5]);
	if (14u + 40u + plen > length) {
		cell_count.dropped_out++;
		return false;
	}
	if (ip[6] == 58 && plen >= 8) {
		const uint8_t *icmp = ip + 40;

		if (icmp[0] == 133 && session6.up) {    /* Router Solicitation */
			v6_ra_send(frame);
			return true;
		}
		if (icmp[0] == 135 && plen >= 24) {     /* Neighbor Solicitation */
			const uint8_t *target = icmp + 8;

			if (session6.up && (memcmp(target, router_ll, 16) == 0 ||
			    (!v6_zero(session6.gw) && memcmp(target, session6.gw, 16) == 0))) {
				v6_na_send(frame, target);
				return true;
			}
			/* DAD or multicast NS for our own address: absorb silently (do not send to modem). */
			cell_count.dropped_out++;
			return false;
		}
		if (ip[24] == 0xff || v6_link_local(ip + 24)) {
			cell_count.dropped_out++;
			return false;
		}
	}
	if (session6.up && cell_routed_v6(frame, length) && hakios_ipa_transmit(hakios_cell_mux(), frame + 14, 40u + plen)) {
		cell_count.to_modem_v6++;
		return true;
	}
	cell_count.dropped_out++;
	return false;
}

/* ---- the link ----------------------------------------------------------------------------------- */

/*
 * Is this IPv4 frame one for the modem? Only what the stack sends through the router: not what it sends to everyone
 * on the link -- the limited broadcast, the subnet's broadcast, a multicast group (mDNS, SSDP, NetBIOS) -- which a LAN
 * keeps to itself, and which the modem would carry to the network, if only to be dropped there.
 */
static bool
cell_routed(const uint8_t *frame, size_t length)
{
	uint32_t to;

	if (length < 14 + 20 || memcmp(frame, router_mac, 6) != 0) {
		return false;
	}
	to = get32(frame + 14 + 16);
	return (to >> 28) != 0xe && to != 0xffffffffu && to != (session.address | ~session.mask);
}

/* A frame from the stack: answered here, or its IP packet to the modem. */
static bool
cell_transmit(mbuf_t packet, size_t length)
{
	uint8_t frame[HAKIOS_NET_FRAME_MAX];
	const uint8_t *udp;
	uint32_t type;
	bool ok;

	if (length < 14 || length > sizeof(frame) || mbuf_copydata(packet, 0, length, frame) != 0) {
		return false;
	}
	type = (uint32_t)frame[12] << 8 | frame[13];
	lck_mtx_lock(&cell_lock);
	if (type == 0x0806) {
		ok = arp_answer(frame, length);
	} else if (type == 0x0800 && dhcp_request(frame, length, &udp)) {
		ok = session.up && dhcp_answer(frame, length, udp);
		if (!ok) {
			cell_count.dropped_out++;       /* (a release, say, or no session yet: not the modem's either) */
		}
	} else if (type == 0x0800) {
		size_t ip_len = length >= 14 + 20 ? ((size_t)frame[14 + 2] << 8 | frame[14 + 3]) : 0;

		if (ip_len < 20 || 14u + ip_len > length) {
			ip_len = length - 14;
		}
		ok = session.up && cell_routed(frame, length) && hakios_ipa_transmit(hakios_cell_mux(), frame + 14, ip_len);
		if (ok) {
			cell_count.to_modem++;
		} else {
			cell_count.dropped_out++;
		}
	} else if (type == 0x86dd) {
		ok = cell_transmit_v6(frame, length);
	} else {
		cell_count.not_ip++;
		ok = false;
	}
	lck_mtx_unlock(&cell_lock);
	return ok;
}

__attribute__((weak)) void
hakios_mpss_ims_packet(__unused uint8_t mux, __unused const uint8_t *packet, __unused size_t length)
{
}

__attribute__((weak)) void
hakios_mpss_ims_after_poll(void)
{
}

/* A packet from the modem: build the 14 B Ethernet header and hand header + IP body directly to net.c. */
static void
cell_receive(uint8_t mux, const uint8_t *packet, size_t length)
{
	uint8_t eth[14];
	uint32_t version = length > 0 ? packet[0] >> 4 : 0;

	/* mux 2 is the modem's IMS IPv6 PDN: Neighbor Discovery is answered in mpss.c */
	if (mux != hakios_cell_mux()) {
		hakios_mpss_ims_packet(mux, packet, length);
		cell_count.dropped_in++;
		return;
	}
	if (length < 20 || length + sizeof(eth) > HAKIOS_NET_FRAME_MAX || (version != 4 && version != 6)) {
		cell_count.dropped_in++;
		return;
	}
	if (cell_trace_mode >= 2 || (cell_trace_mode == 1 && (cell_count.from_modem + cell_count.from_modem_v6) < 32)) {
		printf("cell: %zu bytes from the modem on mux %u (IPv%u)\n", length, mux, version);
	}
	memcpy(eth, cell_mac, 6);
	memcpy(eth + 6, router_mac, 6);
	put16(eth + 12, version == 4 ? 0x0800 : 0x86dd);
	if (version == 4) {
		cell_count.from_modem++;
	} else {
		cell_count.from_modem_v6++;
	}
	hakios_net_input_unit_parts(CELL_UNIT, eth, sizeof(eth), packet, length);
}

static unsigned
cell_poll(void)
{
	static unsigned ticks;
	unsigned got = hakios_ipa_poll(cell_receive);
	bool stopped = false;

	hakios_mpss_ims_after_poll();

	/*
	 * The IPA's data path stopped under a session (the modem driver stops it at the run's end, and a kept modem's session
	 * is not said to be over): nothing more can pass, so the link goes down as if the session had ended, and the stack
	 * stops sending on it (nor are its ARP, DHCP, or ND answered). A session told afterwards brings it up again.
	 */
	if ((session.up || session6.up) && !hakios_ipa_data_ready()) {
		lck_mtx_lock(&cell_lock);
		stopped = (session.up || session6.up) && !hakios_ipa_data_ready();
		if (stopped) {
			session.up = false;
			session6.up = false;
		}
		lck_mtx_unlock(&cell_lock);
	}
	if (stopped) {
		printf("cell: the IPA's data path is stopped: en1's link is taken down\n");
		hakios_net_link_state_unit(CELL_UNIT, false);
	}

	if (++ticks % 30000 == 0 && (cell_count.to_modem != 0 || cell_count.from_modem != 0 || cell_count.to_modem_v6 != 0 ||
	    cell_count.from_modem_v6 != 0 || cell_count.dropped_out != 0)) {
		char line[256];

		hakios_ipa_status(line, sizeof(line));
		printf("cell: so far v4 %llu/%llu v6 %llu/%llu (to/from modem); dropped %llu out, %llu in; %llu non-IP; ARP %llu, DHCP %llu, "
		    "ND %llu; IPA: %s\n", cell_count.to_modem, cell_count.from_modem, cell_count.to_modem_v6, cell_count.from_modem_v6,
		    cell_count.dropped_out, cell_count.dropped_in, cell_count.not_ip, cell_count.arp, cell_count.dhcp, cell_count.nd, line);
	}
	return got;
}

static struct hakios_net_link cell_link = {
	.name = "the modem through the IPA",
	.unit = CELL_UNIT,
	.address = { 0x02, 0x68, 0x61, 0x6b, 0x69, 0x01 },
	.wireless = false,
	.up = false,
	.transmit = cell_transmit,
	.poll = cell_poll,
};

void
hakios_cell_session(bool up, uint32_t address, uint32_t mask, uint32_t gateway, uint32_t dns1, uint32_t dns2, uint32_t mtu)
{
	bool was_up, now_up, changed;
	uint32_t router;

	lck_mtx_lock(&cell_lock);
	was_up = session.up || session6.up;
	changed = session.address != address || session.dns1 != dns1 || session.dns2 != dns2 || session.mtu != mtu;
	session.modem_mask = mask;
	session.modem_gateway = gateway;
	mask = cell_mask(address);
	router = (address & mask) | 1;
	if (router == address) {
		router = (address & mask) | 2;
	}
	session.address = address;
	session.mask = mask;
	session.router = router;
	session.dns1 = dns1;
	session.dns2 = dns2;
	session.mtu = mtu;
	session.up = up && address != 0;
	now_up = session.up || session6.up;
	lck_mtx_unlock(&cell_lock);
	printf("cell: the data session is %s: %u.%u.%u.%u (the modem's mask %u.%u.%u.%u and gateway %u.%u.%u.%u; en1 is told /%u and router "
	    "%u.%u.%u.%u), DNS %u.%u.%u.%u %u.%u.%u.%u, MTU %u%s\n", session.up ? "UP" : "down",
	    address >> 24, (address >> 16) & 0xff, (address >> 8) & 0xff, address & 0xff,
	    session.modem_mask >> 24, (session.modem_mask >> 16) & 0xff, (session.modem_mask >> 8) & 0xff, session.modem_mask & 0xff,
	    gateway >> 24, (gateway >> 16) & 0xff, (gateway >> 8) & 0xff, gateway & 0xff, (unsigned)__builtin_popcount(mask),
	    router >> 24, (router >> 16) & 0xff, (router >> 8) & 0xff, router & 0xff,
	    dns1 >> 24, (dns1 >> 16) & 0xff, (dns1 >> 8) & 0xff, dns1 & 0xff, dns2 >> 24, (dns2 >> 16) & 0xff, (dns2 >> 8) & 0xff, dns2 & 0xff,
	    mtu, cell_attached ? "" : " (no en1: the IPA's data path is not up)");
	if (cell_attached) {
		if (was_up && now_up && changed) {
			/*
			 * (another address, other DNS servers or another MTU while the link stays up: down and up again, so that DHCP
			 * is asked anew, not the old lease kept until it is renewed)
			 */
			hakios_net_link_state_unit(CELL_UNIT, false);
		}
		hakios_net_link_state_unit(CELL_UNIT, now_up);
	}
}

void
hakios_cell_session_v6(bool up, const uint8_t addr[16], uint8_t prefix_len, const uint8_t gw[16],
    const uint8_t dns1[16], const uint8_t dns2[16], uint32_t mtu)
{
	uint8_t z[16] = { 0 };
	const uint8_t *a = addr != NULL ? addr : z;
	const uint8_t *g = gw != NULL ? gw : z;
	const uint8_t *d1 = dns1 != NULL ? dns1 : z;
	const uint8_t *d2 = dns2 != NULL ? dns2 : z;
	bool was_up, now_up, changed, v6_up = up && !v6_zero(a);
	char at[48], gt[48], d1t[48], d2t[48];

	lck_mtx_lock(&cell_lock);
	was_up = session.up || session6.up;
	changed = session6.up != v6_up || session6.prefix_len != prefix_len || session6.mtu != mtu ||
	    memcmp(session6.addr, a, 16) != 0 || memcmp(session6.gw, g, 16) != 0 ||
	    memcmp(session6.dns1, d1, 16) != 0 || memcmp(session6.dns2, d2, 16) != 0;
	memcpy(session6.addr, a, 16);
	memcpy(session6.gw, g, 16);
	memcpy(session6.dns1, d1, 16);
	memcpy(session6.dns2, d2, 16);
	session6.prefix_len = prefix_len;
	session6.mtu = mtu;
	session6.up = v6_up;
	now_up = session.up || session6.up;
	lck_mtx_unlock(&cell_lock);
	v6_text(at, sizeof(at), a);
	v6_text(gt, sizeof(gt), g);
	v6_text(d1t, sizeof(d1t), d1);
	v6_text(d2t, sizeof(d2t), d2);
	printf("cell: the IPv6 data session is %s: %s/%u, gw %s, DNS %s %s, MTU %u%s\n",
	    v6_up ? "UP" : "down", at, prefix_len, gt, d1t, d2t, mtu,
	    cell_attached ? "" : " (no en1: the IPA's data path is not up)");
	if (cell_attached) {
		if (was_up && now_up && changed) {
			hakios_net_link_state_unit(CELL_UNIT, false);
		}
		hakios_net_link_state_unit(CELL_UNIT, now_up);
		if (v6_up) {
			lck_mtx_lock(&cell_lock);
			if (session6.up) {
				v6_ra_send(NULL);
			}
			lck_mtx_unlock(&cell_lock);
		}
	}
}

void hakios_cell_counters(char *to, size_t size);

void
hakios_cell_counters(char *to, size_t size)
{
	if (to == NULL || size == 0) {
		return;
	}
	snprintf(to, size, "v4 %llu/%llu v6 %llu/%llu drop %llu/%llu arp %llu dhcp %llu nd %llu",
	    cell_count.to_modem, cell_count.from_modem, cell_count.to_modem_v6, cell_count.from_modem_v6,
	    cell_count.dropped_out, cell_count.dropped_in, cell_count.arp, cell_count.dhcp, cell_count.nd);
}

void
hakios_cell_attach(void)
{
	uint32_t t = 0;

	if (cell_attached || !hakios_ipa_data_ready()) {
		return;
	}
	PE_parse_boot_argn("modem_ipa_data_trace", &t, sizeof(t));
	cell_trace_mode = t;
	cell_attached = hakios_net_attach(&cell_link);
	printf("cell: en1 attach %s (link %s)\n", cell_attached ? "OK" : "FAILED", (session.up || session6.up) ? "up" : "down");
	if (cell_attached && (session.up || session6.up)) {
		hakios_net_link_state_unit(CELL_UNIT, true);
	}
}
