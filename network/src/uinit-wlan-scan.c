/*
 * uinit-wlan-scan - list nearby wireless networks via nl80211.
 *
 * This is the ONLY Urados binary that uses libnl (LGPL-2.1), and
 * network/Makefile always links it dynamically (-Wl,-Bdynamic). It is
 * deliberately a separate, short-lived process with a plain-text
 * stdout contract, so that:
 *
 *   - uinit-wirelessd and uinit-netd never link libnl at all;
 *   - static linking of an LGPL library (which would require offering
 *     relinkable objects for the library) can never happen by accident;
 *   - the helper can be omitted from an image entirely (wirelessd
 *     still associates via wpa_supplicant; only ad-hoc scanning via
 *     this tool is lost, and wpa_cli SCAN remains available).
 *
 * Output format (one BSS per line, tab-separated, stable for scripts):
 *
 *   SSID \t BSSID \t SIGNAL_DBM \t FREQ_MHZ \t ENCRYPTED \t FLAGS
 *
 * Hidden SSIDs print as empty in the SSID field. Exit status follows
 * the sysexits values in uinit-wireless.h (64 usage, 78 config-ish
 * runtime failures reported on stderr).
 *
 * Usage: uinit-wlan-scan [--interface IFNAME] [--help] [--version]
 * With no --interface, the first wireless interface found via nl80211
 * (phy enumeration) is scanned.
 */
#include <errno.h>
#include <net/if.h>
#include <netlink/genl/genl.h>
#include <netlink/genl/family.h>
#include <netlink/genl/ctrl.h>
#include <netlink/msg.h>
#include <netlink/netlink.h>
#include <netlink/socket.h>
#include <linux/nl80211.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WLAN_SCAN_VERSION "0.1.0"
#define WLAN_SCAN_MAX_RESULTS 64

struct scan_ctx {
	struct nl_sock *sock;
	int family_id;
	int ifindex;
	int seen;
	struct {
		char ssid[33];
		unsigned char bssid[6];
		int signal_dbm;
		int frequency;
		int encrypted;
	} results[WLAN_SCAN_MAX_RESULTS];
	int nresults;
};

static int parse_bss(struct nl_msg *msg, void *arg)
{
	struct scan_ctx *ctx = arg;
	struct nlattr *bss_tb[NL80211_BSS_MAX + 1];
	struct nlattr *attrs[NL80211_ATTR_MAX + 1];

	if (genlmsg_parse(nlmsg_hdr(msg), 0, attrs, NL80211_ATTR_MAX, NULL) < 0)
		return 0;
	if (!attrs[NL80211_ATTR_BSS])
		return 0;
	if (nla_parse_nested(bss_tb, NL80211_BSS_MAX,
			     attrs[NL80211_ATTR_BSS], NULL) < 0)
		return 0;
	if (ctx->nresults >= WLAN_SCAN_MAX_RESULTS)
		return 0;

	memset(&ctx->results[ctx->nresults], 0, sizeof(ctx->results[0]));
	if (bss_tb[NL80211_BSS_BSSID] && nla_len(bss_tb[NL80211_BSS_BSSID]) >= 6)
		memcpy(ctx->results[ctx->nresults].bssid,
		       nla_data(bss_tb[NL80211_BSS_BSSID]), 6);
	if (bss_tb[NL80211_BSS_INFORMATION_ELEMENTS]) {
		/* SSID lives in the information elements (tag 0). Parse
		 * the IE stream for it; hidden SSIDs have length 0. */
		const unsigned char *ies = nla_data(bss_tb[NL80211_BSS_INFORMATION_ELEMENTS]);
		int ies_len = (int)nla_len(bss_tb[NL80211_BSS_INFORMATION_ELEMENTS]);
		int off = 0;

		while (off + 2 <= ies_len) {
			unsigned char tag = ies[off];
			unsigned char elen = ies[off + 1];

			if (off + 2 + elen > ies_len)
				break;
			if (tag == 0 && elen > 0) {
				int copy = elen > 32 ? 32 : elen;

				memcpy(ctx->results[ctx->nresults].ssid,
				       ies + off + 2, (size_t)copy);
				ctx->results[ctx->nresults].ssid[copy] = '\0';
			}
			off += 2 + elen;
		}
	}
	/* Signal strength: prefer dBm (s32, hundredths of dBm); fall back
	 * to the unspec s8 value when the driver does not report MBM. */
	if (bss_tb[NL80211_BSS_SIGNAL_MBM])
		ctx->results[ctx->nresults].signal_dbm =
			(int)nla_get_s32(bss_tb[NL80211_BSS_SIGNAL_MBM]) / 100;
	else if (bss_tb[NL80211_BSS_SIGNAL_UNSPEC])
		ctx->results[ctx->nresults].signal_dbm =
			(int)(int8_t)nla_get_s8(bss_tb[NL80211_BSS_SIGNAL_UNSPEC]);
	if (bss_tb[NL80211_BSS_FREQUENCY])
		ctx->results[ctx->nresults].frequency =
			(int)nla_get_u32(bss_tb[NL80211_BSS_FREQUENCY]);
	if (bss_tb[NL80211_BSS_CAPABILITY]) {
		unsigned short cap = nla_get_u16(bss_tb[NL80211_BSS_CAPABILITY]);

		ctx->results[ctx->nresults].encrypted = (cap & 0x0010) != 0;
	}
	ctx->nresults++;
	return 0;
}

static int finish_cb(struct nl_msg *msg, void *arg)
{
	(void)msg;
	(void)arg;
	return NL_SKIP;
}

static int error_cb(struct nl_msg *msg, void *arg)
{
	(void)msg;
	(void)arg;
	return NL_STOP;
}

static void print_usage(FILE *out)
{
	fprintf(out,
		"Usage: uinit-wlan-scan [--interface IFNAME] [--help] [--version]\n"
		"\n"
		"  --interface IFNAME  wireless interface to scan (default: first found)\n"
		"  Output: SSID, BSSID, signal dBm, frequency MHz, encrypted, flags\n"
		"  per line, tab-separated. Hidden SSIDs have an empty SSID field.\n");
}

int main(int argc, char **argv)
{
	const char *ifname = NULL;
	struct scan_ctx ctx;
	struct nl_sock *sock;
	struct nl_msg *msg;
	int family_id, ifindex = 0;
	int i, err = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			print_usage(stdout);
			return 0;
		}
		if (!strcmp(argv[i], "--version")) {
			puts("uinit-wlan-scan " WLAN_SCAN_VERSION);
			return 0;
		}
		if (!strcmp(argv[i], "--interface") && i + 1 < argc) {
			ifname = argv[++i];
		} else {
			print_usage(stderr);
			return 64;
		}
	}

	memset(&ctx, 0, sizeof(ctx));
	sock = nl_socket_alloc();
	if (!sock) {
		fprintf(stderr, "uinit-wlan-scan: cannot allocate netlink socket\n");
		return 1;
	}
	ctx.sock = sock;
	if (genl_connect(sock) < 0) {
		fprintf(stderr, "uinit-wlan-scan: cannot connect to generic netlink\n");
		nl_socket_free(sock);
		return 1;
	}
	family_id = genl_ctrl_resolve(sock, "nl80211");
	if (family_id < 0) {
		fprintf(stderr, "uinit-wlan-scan: nl80211 family not found (no wireless?)\n");
		nl_socket_free(sock);
		return 1;
	}
	ctx.family_id = family_id;

	if (ifname) {
		ifindex = (int)if_nametoindex(ifname);
		if (!ifindex) {
			fprintf(stderr, "uinit-wlan-scan: unknown interface %s\n", ifname);
			nl_socket_free(sock);
			return 1;
		}
	} else {
		/* First interface with an nl80211 wiphy: try GET_INTERFACE
		 * is complex without a known index; instead probe common
		 * names via if_nametoindex and let TRIGGER_SCAN fail
		 * cleanly for non-wireless ones. Simpler and portable:
		 * enumerate /sys/class/net for phy80211 (no libnl needed
		 * for this step, matching wirelessd's discovery). */
		FILE *f = popen("ls /sys/class/net/*/phy80211 2>/dev/null | head -n1", "r");
		char line[256];

		if (f && fgets(line, sizeof(line), f)) {
			char *slash = strrchr(line, '/');
			char *nl = strchr(line, '\n');

			if (nl)
				*nl = '\0';
			if (slash && slash[-1] == '/') {
				/* line is /sys/class/net/<if>/phy80211;
				 * walk back to the component before last. */
				char *end = slash;

				*end = '\0';
				slash = strrchr(line, '/');
				if (slash)
					ifname = strdup(slash + 1);
			}
		}
		if (f)
			pclose(f);
		if (!ifname) {
			fprintf(stderr, "uinit-wlan-scan: no wireless interface found\n");
			nl_socket_free(sock);
			return 1;
		}
		ifindex = (int)if_nametoindex(ifname);
		if (!ifindex) {
			fprintf(stderr, "uinit-wlan-scan: unknown interface %s\n", ifname);
			nl_socket_free(sock);
			return 1;
		}
	}
	ctx.ifindex = ifindex;

	/* Trigger a scan, then dump results. GET_SCAN dump requires a
	 * prior trigger on some drivers; wpa_supplicant normally keeps
	 * results fresh, but a standalone scan must trigger its own. */
	msg = nlmsg_alloc();
	if (!msg) {
		nl_socket_free(sock);
		return 1;
	}
	genlmsg_put(msg, 0, 0, family_id, 0, NLM_F_ACK, NL80211_CMD_TRIGGER_SCAN, 0);
	nla_put_u32(msg, NL80211_ATTR_IFINDEX, (uint32_t)ifindex);
	err = nl_send_auto(sock, msg);
	nlmsg_free(msg);
	if (err < 0) {
		fprintf(stderr, "uinit-wlan-scan: cannot trigger scan: %s\n",
			nl_geterror(err));
		nl_socket_free(sock);
		return 1;
	}
	/* Brief wait for the scan to complete before dumping. nl80211
	 * scans take ~1-3 s on typical hardware; poll GET_SCAN until
	 * results appear or ~5 s elapse. */
	{
		struct nl_cb *cb = nl_cb_alloc(NL_CB_DEFAULT);

		nl_cb_set(cb, NL_CB_VALID, NL_CB_CUSTOM, parse_bss, &ctx);
		nl_cb_set(cb, NL_CB_FINISH, NL_CB_CUSTOM, finish_cb, NULL);
		nl_cb_set(cb, NL_CB_ACK, NL_CB_CUSTOM, error_cb, NULL);
		nl_socket_set_cb(sock, cb);

		for (int attempt = 0; attempt < 10 && ctx.nresults == 0; attempt++) {
			usleep(500000);
			msg = nlmsg_alloc();
			genlmsg_put(msg, 0, 0, family_id, 0, NLM_F_DUMP,
				    NL80211_CMD_GET_SCAN, 0);
			nla_put_u32(msg, NL80211_ATTR_IFINDEX, (uint32_t)ifindex);
			if (nl_send_auto(sock, msg) >= 0) {
				nl_recvmsgs_default(sock);
				nl_wait_for_ack(sock);
			}
			nlmsg_free(msg);
		}
		nl_cb_put(cb);
	}

	for (i = 0; i < ctx.nresults; i++) {
		unsigned char *b = ctx.results[i].bssid;

		printf("%s\t%02x:%02x:%02x:%02x:%02x:%02x\t%d\t%d\t%d\t%s\n",
		       ctx.results[i].ssid, b[0], b[1], b[2], b[3], b[4], b[5],
		       ctx.results[i].signal_dbm, ctx.results[i].frequency,
		       ctx.results[i].encrypted ? 1 : 0,
		       ctx.results[i].encrypted ? "[WPA/WPA2]" : "[ESS]");
	}
	nl_socket_free(sock);
	return 0;
}
