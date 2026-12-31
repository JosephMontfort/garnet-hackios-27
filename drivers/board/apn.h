/*
 * Which APN a data session is started with when the modem's default profile is refused (2026-12-16, issue #7). The modem keeps one
 * list of profiles for every SIM: it is the last SIM's, as Android left it, so after a change of SIM the default one names the other
 * carrier's APN, and the SIM's own access list refuses it. Tried then, in this order, one at each refusal: the profiles that name
 * the APN of this SIM's carrier, by their number; that APN by name, in capitals and in small letters (a list may compare them
 * exactly); every other profile that is for the internet. Then the default one again. No calls to the system: workbench/apn_test.c.
 */
#ifndef BOARD_APN_H
#define BOARD_APN_H

#define APN_PROFILES    16

struct apn_list {
	unsigned count;
	struct { uint8_t number; char apn[64]; } profile[APN_PROFILES];
};

struct apn_choice {
	uint8_t profile;        /* 0: by name */
	char    apn[64];
};

static char
apn_small(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static bool
apn_same(const char *a, const char *b)
{
	while (*a != 0 && apn_small(*a) == apn_small(*b)) {
		a++;
		b++;
	}
	return apn_small(*a) == apn_small(*b);
}

/* "cmnet" for a SIM of China Mobile ...: by its ICCID (89 86 and two digits), else by the network; NULL: not in the table */
static const char *
apn_of_sim(const char *iccid, int mcc, int mnc)
{
	static const struct { uint32_t iccid, mnc; const char *apn; } china[] = {      /* bit n: 8986 + n, MNC n */
		{ 1u << 0 | 1u << 2 | 1u << 4 | 1u << 7 | 1u << 8, 1u << 0 | 1u << 2 | 1u << 4 | 1u << 7 | 1u << 8, "cmnet" },
		{ 1u << 1 | 1u << 6 | 1u << 9, 1u << 1 | 1u << 6 | 1u << 9, "3gnet" },
		{ 1u << 3 | 1u << 5 | 1u << 11, 1u << 3 | 1u << 5 | 1u << 11 | 1u << 12, "ctnet" },
	};

	if (iccid != NULL && iccid[0] == '8' && iccid[1] == '9' && iccid[2] == '8' && iccid[3] == '6') {
		if (iccid[4] >= '0' && iccid[4] <= '9' && iccid[5] >= '0' && iccid[5] <= '9') {
			unsigned issuer = (unsigned)(iccid[4] - '0') * 10 + (unsigned)(iccid[5] - '0');

			for (unsigned i = 0; issuer < 32 && i < sizeof(china) / sizeof(china[0]); i++) {
				if (china[i].iccid & 1u << issuer) {
					return china[i].apn;
				}
			}
		}
	}
	for (unsigned i = 0; mcc == 460 && mnc >= 0 && mnc < 32 && i < sizeof(china) / sizeof(china[0]); i++) {
		if (china[i].mnc & 1u << mnc) {
			return china[i].apn;
		}
	}
	/* India: Reliance Jio (MCC 405, e.g., 405-869 verified on Garnet Jio True5G NR_SA) */
	if (mcc == 405 && (mnc == 840 || (mnc >= 854 && mnc <= 874))) {
		return "jionet";
	}
	/* India: Airtel (404/405), Vi/Vodafone-Idea (404), BSNL (404) common internet APNs */
	if (mcc == 404 && (mnc == 2 || mnc == 3 || mnc == 10 || mnc == 16 || mnc == 31 || mnc == 40 || mnc == 45 ||
	    mnc == 49 || mnc == 70 || mnc == 90 || mnc == 92 || mnc == 93 || mnc == 94 || mnc == 95 || mnc == 96 ||
	    mnc == 97 || mnc == 98)) {
		return "airtelgprs.com";
	}
	if (mcc == 404 && (mnc == 1 || mnc == 4 || mnc == 5 || mnc == 7 || mnc == 11 || mnc == 12 || mnc == 13 ||
	    mnc == 14 || mnc == 15 || mnc == 19 || mnc == 20 || mnc == 22 || mnc == 24 || mnc == 27 || mnc == 30 ||
	    mnc == 43 || mnc == 46 || mnc == 56 || mnc == 60 || mnc == 82 || mnc == 84 || mnc == 86 || mnc == 88 ||
	    mnc == 89)) {
		return "www";
	}
	if (mcc == 404 && (mnc == 34 || mnc == 38 || mnc == 51 || mnc == 53 || mnc == 54 || mnc == 55 || mnc == 57 ||
	    mnc == 58 || mnc == 59 || mnc == 62 || mnc == 64 || mnc == 66 || mnc == 71 || mnc == 72 || mnc == 73 ||
	    mnc == 74 || mnc == 75 || mnc == 76 || mnc == 77 || mnc == 80 || mnc == 81)) {
		return "bsnlnet";
	}
	/* Global fallbacks only when modem profile list yields no match */
	if (mcc == 310 && (mnc == 260 || mnc == 240 || mnc == 200 || mnc == 210 || mnc == 220 || mnc == 230 || mnc == 250 ||
	    mnc == 270 || mnc == 310 || mnc == 490 || mnc == 660 || mnc == 800)) {
		return "fast.t-mobile.com";
	}
	if (mcc == 310 && (mnc == 410 || mnc == 170 || mnc == 150 || mnc == 380 || mnc == 950)) {
		return "nxtgenphone";
	}
	if (mcc == 234 && mnc == 15) {
		return "wap.vodafone.co.uk";
	}
	if (mcc == 234 && mnc == 20) {
		return "three.co.uk";
	}
	if (mcc == 262 && mnc == 1) {
		return "internet.telekom";
	}
	if (mcc == 262 && mnc == 2) {
		return "web.vodafone.de";
	}
	if (mcc == 208 && mnc == 1) {
		return "orange";
	}
	if (mcc == 208 && mnc == 15) {
		return "free";
	}
	if (mcc == 525 && mnc == 1) {
		return "e-ideas";
	}
	return NULL;
}

/* not for the internet: calls, emergencies, picture messages, the old WAP gateways, the carrier's own, V2X */
static bool
apn_special(const char *apn)
{
	static const char *const words[] = { "ims", "sos", "emerg", "mms", "wap", "xcap", "admin", "supl", "fota",
		"v2x", "non_ip", "hos", "cbs" };

	if (apn[0] == 0) {
		return true;
	}
	for (unsigned w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
		for (const char *at = apn; *at != 0; at++) {
			unsigned n = 0;

			while (words[w][n] != 0 && apn_small(at[n]) == words[w][n]) {
				n++;
			}
			if (words[w][n] == 0) {
				return true;
			}
		}
	}
	return false;
}

/* the TURN-th choice (from 0) after the default profile; false: there are no more */
static bool
apn_choose(const struct apn_list *list, const char *iccid, int mcc, int mnc, unsigned turn, struct apn_choice *out)
{
	const char *own = apn_of_sim(iccid, mcc, mnc);

	bzero(out, sizeof(*out));
	for (unsigned pass = 0; pass < 3; pass++) {
		if (pass == 1) {
			for (unsigned small = 0; own != NULL && small < 2; small++) {
				if (turn-- == 0) {
					for (unsigned i = 0; own[i] != 0; i++) {
						out->apn[i] = !small && own[i] >= 'a' && own[i] <= 'z' ? (char)(own[i] - 32) : own[i];
					}
					return true;
				}
			}
			continue;
		}
		for (unsigned i = 0; i < list->count && i < APN_PROFILES; i++) {
			const char *apn = list->profile[i].apn;
			bool mine = own != NULL && apn_same(apn, own);

			if ((pass == 0 ? mine : !mine && !apn_special(apn)) && turn-- == 0) {
				out->profile = list->profile[i].number;
				strlcpy(out->apn, apn, sizeof(out->apn));
				return true;
			}
		}
	}
	return false;
}

/* is it the APN that was refused? (QMI WDS's verbose reason: type 2 internal 263 INVALID_APN; type 3 call manager
 * 1042 the SIM's access list; type 6 the network's own: 8 barred, 27 unknown APN, 29 authentication, 32 / 33 not supported / not subscribed) */
static bool
apn_refused(unsigned type, unsigned reason)
{
	return (type == 2 && reason == 263) ||
	    (type == 3 && reason == 1042) ||
	    (type == 6 && (reason == 8 || reason == 27 || reason == 29 || reason == 32 || reason == 33));
}
#endif
