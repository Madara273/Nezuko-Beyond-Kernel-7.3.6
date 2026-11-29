// SPDX-License-Identifier: GPL-2.0-only

#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/glob.h>
#include <linux/inet.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/ktime.h>
#include <linux/unaligned.h>
#include <net/tcp.h>
#include "recovered_apps.h"
#include "tmgp_sgame.h"
#include "log_stream.h"
#include "heytap_market.h"
#include "../include/netlink_api.h"

#define CHARACTER_SIZE 128
#define PAYLOAD_LIMIT 4095
#define APP_COUNT 47
#define IP_LIMIT 1024
#define APP_ID(v) ((u32)(((v) >> 16) & 0xffff))
enum app_policy {
	POLICY_RETRY, POLICY_GAME, POLICY_GAME_FINAL, POLICY_STUN,
	POLICY_MEETING, POLICY_VOICE, POLICY_MEDIA, POLICY_YOUTUBE,
};
struct app_entry {
	u32 uid, id, scene, entered;
	u32 uid_offset, has_offset;
	enum app_policy policy;
	u32 retries;
};
#define APP(field, number, kind, attempts) { .id = number, \
	.uid_offset = offsetof(Netlink__Proto__RequestSetDpiUid, field), \
	.has_offset = offsetof(Netlink__Proto__RequestSetDpiUid, has_##field), \
	.policy = kind, .retries = attempts }
#define REQUIRED(field, number) { .id = number, \
	.uid_offset = offsetof(Netlink__Proto__RequestSetDpiUid, field), .has_offset = U32_MAX }
static struct app_entry apps[APP_COUNT] = {
	REQUIRED(tmgpsgameuid, 1), REQUIRED(haytapmarketuid, 2), REQUIRED(logkituid, 3),
	APP(zoomuid, 4, POLICY_MEETING, 0),
	APP(tencentmeetinguid, 5, POLICY_MEETING, 0),
	APP(wechatuid, 6, POLICY_MEDIA, 10),
	APP(douyuuid, 7, POLICY_MEDIA, 5), APP(huyauid, 8, POLICY_MEDIA, 5),
	APP(youkuuid, 9, POLICY_MEDIA, 5), APP(iqiyiuid, 10, POLICY_MEDIA, 5),
	APP(bilibiliuid, 11, POLICY_MEDIA, 9), APP(douyinuid, 12, POLICY_MEDIA, 31),
	APP(kuaishouuid, 13, POLICY_MEDIA, 1), APP(qquid, 14, POLICY_MEDIA, 10),
	APP(lolmuid, 15, POLICY_VOICE, 0), APP(douyinliteuid, 16, POLICY_MEDIA, 31),
	APP(kuaishouliteuid, 17, POLICY_MEDIA, 1), APP(youtubeuid, 18, POLICY_YOUTUBE, 0),
	APP(tiktokuid, 19, POLICY_MEDIA, 0), APP(whatsappuid, 20, POLICY_MEDIA, 0),
	APP(lineuid, 21, POLICY_MEDIA, 0), APP(mlbbuid, 22, POLICY_GAME_FINAL, 0),
	APP(freefireuid, 23, POLICY_GAME_FINAL, 0), APP(freefiremaxuid, 24, POLICY_GAME_FINAL, 0),
	APP(pubguid, 25, POLICY_GAME, 0), APP(pubgnewstateuid, 26, POLICY_GAME, 0),
	APP(sgameglobaluid, 27, POLICY_GAME, 0), APP(jkchessuid, 28, POLICY_GAME, 0),
	APP(cnpubguid, 29, POLICY_GAME, 0), APP(xhsuid, 30, POLICY_MEDIA, 5),
	APP(teamsuid, 31, POLICY_MEDIA, 0), APP(partyuid, 33, POLICY_GAME, 0),
	APP(tmgpcfuid, 34, POLICY_GAME_FINAL, 0), APP(codmuid, 35, POLICY_GAME_FINAL, 0),
	APP(fcmobileuid, 36, POLICY_GAME_FINAL, 0), APP(efootballuid, 37, POLICY_GAME_FINAL, 0),
	APP(garenarovuid, 38, POLICY_GAME_FINAL, 0), APP(weibouid, 39, POLICY_RETRY, 10),
	APP(facebookuid, 40, POLICY_STUN, 0), APP(messengeruid, 41, POLICY_STUN, 0),
	APP(instagramuid, 42, POLICY_STUN, 0), APP(telegramuid, 43, POLICY_STUN, 0),
	APP(mojindiauid, 44, POLICY_MEDIA, 0), APP(genshinuid, 48, POLICY_GAME, 0),
	APP(imouid, 49, POLICY_MEDIA, 0), APP(deepseekuid, 51, POLICY_RETRY, 5),
	APP(baidunetdiskuid, 52, POLICY_MEDIA, 0),
};
enum character_field {
	TRANSPORT, PORT, URL, HTTP_TYPE, HTTP_FIELD, DOWN_THRESHOLD, UP_THRESHOLD,
	UP_MAGIC, PACKET_THRESHOLD, TLS_SNI, GQUIC_SNI, MIN_LENGTH, MAX_LENGTH,
	CHARACTER_FIELDS
};
struct stream_rule {
	struct list_head list;
	u64 id;
	char value[CHARACTER_FIELDS][CHARACTER_SIZE];
	u8 magic[64];
	u32 magic_len, min_len, max_len, threshold, up_threshold, down_threshold;
};
struct ip_rule {
	struct list_head list;
	u32 uid;
	u64 stream;
	bool v6;
	union { __be32 v4; struct in6_addr v6; } addr;
};
struct flow_state {
	u32 packets, up_packets, down_packets, ack_packets;
	u32 magic_packets; bool voice_magic; u64 magic_start;
	u32 up_bytes, down_bytes;
	u64 window_start;
	char hostname[128];
};
static_assert(sizeof(struct flow_state) <= sizeof(((dpi_match_data_t *)0)->recovered_private));
static_assert(offsetof(dpi_match_data_t, packet_count) == 64);
static_assert(offsetof(dpi_match_data_t, state) == 68);
static_assert(offsetof(dpi_match_data_t, dpi_result) == 72);
static DEFINE_SPINLOCK(app_lock);
static DEFINE_MUTEX(uid_lock);
static LIST_HEAD(stream_rules);
static LIST_HEAD(ip_rules);
static u32 rule_count, ip_count;
static __be32 cnpubg_server4;
static struct in6_addr cnpubg_server6;
static int app_match(struct sk_buff *skb, int dir, dpi_match_data_t *data);

static struct app_entry *find_uid(u32 uid)
{
	int i;
	for (i = 0; i < APP_COUNT; i++)
		if (apps[i].uid && apps[i].uid == uid)
			return &apps[i];
	return NULL;
}
static struct app_entry *find_id(u32 id)
{
	int i;
	for (i = 0; i < APP_COUNT; i++)
		if (apps[i].id == id)
			return &apps[i];
	return NULL;
}
static void finish_match(dpi_match_data_t *data, u64 id)
{
	data->dpi_result = id;
	data->state = DPI_MATCH_STATE_COMPLETE;
}
/* OEM split_str_by_symbol uses ',': glob alternatives for SNI/ports and
 * substring alternatives for HTTP request fields. Empty settings never match.
 */
static bool alternatives(const char *settings, const char *text, bool glob, bool all)
{
	char token[CHARACTER_SIZE];
	const char *p = settings, *end;
	bool any = false, hit;
	size_t n;
	if (!settings || !*settings || !text || !*text)
		return false;
	do {
		end = strpbrk(p, all ? "+" : ",");
		n = end ? end - p : strlen(p);
		if (n && n < sizeof(token)) {
			memcpy(token, p, n); token[n] = 0;
			hit = glob ? glob_match(token, text) : strstr(text, token) != NULL;
			if (!hit && all) return false;
			if (hit) { any = true; if (!all) return true; }
		}
		p = end ? end + 1 : NULL;
	} while (p);
	return any;
}
/* Parse a bounded TLS ClientHello, including the variable-length session,
 * cipher and compression lists and extension blocks. */
static bool tls_hostname(const u8 *p, size_t n, char *out, size_t capacity)
{
	size_t pos = 5, end, len, ext_end;
	if (n < 44 || p[0] != 22 || p[5] != 1) return false;
	end = min_t(size_t, n, 5 + get_unaligned_be16(p + 3));
	pos += 4 + 2 + 32;
	if (pos >= end) return false;
	len = p[pos++]; if (len > end - pos) return false; pos += len;
	if (end - pos < 2) return false;
	len = get_unaligned_be16(p + pos); pos += 2;
	if (len > end - pos) return false; pos += len;
	if (pos >= end) return false;
	len = p[pos++]; if (len > end - pos) return false; pos += len;
	if (end - pos < 2) return false;
	len = get_unaligned_be16(p + pos); pos += 2;
	if (len > end - pos) return false; end = pos + len;
	while (end - pos >= 4) {
		u16 type = get_unaligned_be16(p + pos);
		len = get_unaligned_be16(p + pos + 2); pos += 4;
		if (len > end - pos) return false;
		ext_end = pos + len;
		if (type == 0 && len >= 5) {
			pos += 2;
			while (ext_end - pos >= 3) {
				u8 kind = p[pos++];
				len = get_unaligned_be16(p + pos); pos += 2;
				if (len > ext_end - pos) return false;
				if (!kind && len && len < capacity) {
					memcpy(out, p + pos, len); out[len] = 0; return true;
				}
				pos += len;
			}
			return false;
		}
		pos = ext_end;
	}
	return false;
}
/* GQUIC Q03[4-6] CHLO tag table. IETF QUIC encrypted Initials are not
 * interchangeable with this unencrypted legacy handshake. */
static bool gquic_hostname(const u8 *p, size_t n, char *out, size_t capacity)
{
	u32 pos, pnlen[] = { 1, 2, 4, 6 }, count, table, value, previous = 0, finish, i;
	u8 frame;
	if (n < 13 || !(p[0] & 1) || (p[0] & 2)) return false;
	pos = (p[0] & 8) + 1;
	if (pos + 4 > n || memcmp(p + pos, "Q03", 3) || p[pos + 3] < '4' || p[pos + 3] > '6') return false;
	pos = (p[0] & 8) + 5 + pnlen[(p[0] >> 4) & 3] + 12;
	if (pos + 2 > n || !(p[pos] & 0x80) || p[pos + 1] != 1) return false;
	frame = p[pos];
	pos += 2 + (frame & 3) + ((frame >> 4) & 2) + (((frame >> 2) & 7) ? ((frame >> 2) & 7) + 1 : 0);
	if (pos + 8 > n || memcmp(p + pos, "CHLO", 4)) return false;
	count = get_unaligned_le16(p + pos + 4); table = pos + 8;
	if (count > (n - table) / 8) return false;
	value = table + count * 8;
	for (i = 0; i < count; i++) {
		finish = get_unaligned_le32(p + table + i * 8 + 4);
		if (finish < previous || finish > n - value) return false;
		if (!memcmp(p + table + i * 8, "SNI\0", 4)) {
			u32 len = finish - previous;
			if (!len || len >= capacity) return false;
			memcpy(out, p + value + previous, len); out[len] = 0; return true;
		}
		previous = finish;
	}
	return false;
}
static char *read_payload(struct sk_buff *skb, dpi_match_data_t *data,
			  u32 *length, bool *ack)
{
	int offset = skb_transport_offset(skb), header;
	struct tcphdr tcp, *th;
	struct udphdr udp, *uh;
	char *payload;
	*length = 0; *ack = false;
	if (data->tuple.protocol == IPPROTO_TCP) {
		th = skb_header_pointer(skb, offset, sizeof(tcp), &tcp);
		if (!th || th->doff < 5 || th->syn) return NULL;
		header = th->doff * 4; *ack = th->ack;
	} else if (data->tuple.protocol == IPPROTO_UDP) {
		uh = skb_header_pointer(skb, offset, sizeof(udp), &udp);
		if (!uh || ntohs(uh->len) < sizeof(udp)) return NULL;
		header = sizeof(udp);
	} else return NULL;
	if (offset < 0 || offset + header > skb->len) return NULL;
	*length = min_t(u32, skb->len - offset - header, PAYLOAD_LIMIT);
	payload = kmalloc(*length + 1, GFP_ATOMIC);
	if (!payload) { *length = 0; return NULL; }
	if (skb_copy_bits(skb, offset + header, payload, *length)) { kfree(payload); *length = 0; return NULL; }
	payload[*length] = 0;
	return payload;
}
static bool port_match(const struct stream_rule *rule, u16 port)
{
	char text[6];
	if ((APP_ID(rule->id) == 13 || APP_ID(rule->id) == 17) && (rule->id & 0xffff) == 0x103) {
		char ranges[CHARACTER_SIZE], *next = ranges, *token;
		u32 bounds[4], count = 0;
		strscpy(ranges, rule->value[PORT], sizeof(ranges));
		while ((token = strsep(&next, ",")) && count < 4) {
			if (kstrtou32(token, 10, &bounds[count++])) return false;
		}
		return (count >= 2 && port >= bounds[0] && port <= bounds[1]) ||
		       (count >= 4 && port >= bounds[2] && port <= bounds[3]);
	}
	snprintf(text, sizeof(text), "%u", port);
	return alternatives(rule->value[PORT], text, true, false);
}
static bool http_match(const struct stream_rule *rule, const char *payload, u32 length)
{
	char line[1024];
	const char *end;
	u32 n;
	if (!payload || !length || !rule->value[HTTP_FIELD][0]) return false;
	end = strnstr(payload, "\r\n", length);
	if (!end) return false;
	n = end - payload;
	if (n >= sizeof(line)) return false;
	memcpy(line, payload, n); line[n] = 0;
	if (rule->value[HTTP_TYPE][0] && !strstr(line, rule->value[HTTP_TYPE])) return false;
	return alternatives(rule->value[HTTP_FIELD], line, false, false);
}
static bool transport_match(const struct stream_rule *rule, u8 protocol)
{
	const char *v = rule->value[TRANSPORT];
	if (!*v) return true;
	if (!strcasecmp(v, "udp") || !strcmp(v, "17")) return protocol == IPPROTO_UDP;
	if (!strcasecmp(v, "tcp") || !strcmp(v, "6")) return protocol == IPPROTO_TCP;
	return false;
}
static bool rule_match(const struct stream_rule *r, struct app_entry *app,
		       dpi_match_data_t *data, struct flow_state *flow,
		       const char *payload, u32 length, const char *tls, const char *quic,
		       int dir, bool ack)
{
	u32 kind = r->id & 0xffff;
	bool selector = false, have_content = false;
	if (!transport_match(r, data->tuple.protocol)) return false;
	if (length < r->min_len || length > r->max_len) return false;
	if (app->id == 12 && ((kind == 0x103 && !(app->scene & 1)) ||
	    ((kind == 0x101 || kind == 0x102) && (app->scene & 1)))) return false;
	if (app->id == 15 && kind == 0x102 && flow->voice_magic && dir &&
	    r->up_threshold && flow->up_packets >= r->up_threshold) return true;
	if (r->value[TLS_SNI][0]) {
		bool all = app->id == 20 || app->id == 21;
		if (data->tuple.protocol != IPPROTO_TCP || !dir) return false;
		selector = alternatives(r->value[TLS_SNI], tls, !all, all);
		have_content = true;
	}
	if (r->value[GQUIC_SNI][0] && data->tuple.protocol == IPPROTO_UDP && dir) {
		selector |= alternatives(r->value[GQUIC_SNI], quic, true, false);
		have_content = true;
	}
	if (r->value[HTTP_FIELD][0] && data->tuple.protocol == IPPROTO_TCP && dir) {
		selector |= http_match(r, payload, length);
		have_content = true;
	}
	if (r->magic_len) {
		if (data->tuple.protocol != IPPROTO_UDP) return false;
		if (app->id == 48 && payload && length == r->magic_len && length >= 12) {
			u8 masked[64];
			memcpy(masked, payload, length); memset(masked + 4, 0, 8);
			selector |= !memcmp(masked, r->magic, length);
		} else selector |= dir && length == r->magic_len && payload && !memcmp(payload, r->magic, r->magic_len);
		have_content = true;
	}
	if (have_content) {
		if (!selector) return false;
		if (r->value[PORT][0] && !port_match(r, data->tuple.peer_port)) return false;
		return true;
	}
	if (r->value[PORT][0]) {
		if (!port_match(r, data->tuple.peer_port)) return false;
		/* A port-only game character has a known transport even if the
		 * daemon leaves transportProtocol empty. */
		if (!r->value[TRANSPORT][0]) {
			bool tcp_rule = (app->id == 22 && (kind == 0x102 || kind == 0x201 || kind == 0x202)) ||
				((app->id == 23 || app->id == 24) && kind == 0x201) ||
				(app->id == 28 && kind == 0x201) || app->id == 34 || app->id == 7;
			if (data->tuple.protocol != (tcp_rule ? IPPROTO_TCP : IPPROTO_UDP)) return false;
		}
		if (app->id == 29 && kind == 0x101) {
			if (length == 33) {
				if (data->tuple.is_ipv6) memcpy(&cnpubg_server6, data->tuple.peer_ipv6, 16);
				else cnpubg_server4 = data->tuple.peer_ip;
			}
			if (data->tuple.is_ipv6 ? memcmp(&cnpubg_server6, data->tuple.peer_ipv6, 16) : cnpubg_server4 != data->tuple.peer_ip) return false;
			if (!r->threshold || flow->packets < r->threshold) return false;
		}
		return true;
	}
	/* Scene-driven RTP identification uses the daemon's explicit packet
	 * threshold; no synthetic stream is assigned without configuration. */
	if (data->tuple.protocol == IPPROTO_UDP && app->entered == 1 &&
	    ((app->scene == 4 && kind == 0x101) || (app->scene == 5 && kind == 0x102)))
		return r->threshold && flow->packets >= r->threshold;
	if (app->id == 15 && kind == 0x102 && flow->voice_magic && dir)
		return r->up_threshold && flow->up_packets >= r->up_threshold;
	if (app->id == 49 && kind == 0x101 && data->tuple.protocol == IPPROTO_UDP && data->tuple.peer_port >= 10000)
		return r->threshold && flow->packets >= r->threshold;
	if (app->id == 21 && kind == 0x101 && data->tuple.protocol == IPPROTO_UDP && data->tuple.peer_port >= 10000)
		return r->threshold && flow->packets >= r->threshold;
	return false;
}
static bool configured_match_locked(struct app_entry *app, dpi_match_data_t *data,
				     struct flow_state *flow, const char *payload, u32 length,
				     const char *tls, const char *quic, int dir, bool ack)
{
	struct stream_rule *r;
	list_for_each_entry(r, &stream_rules, list) {
		if (APP_ID(r->id) != app->id) continue;
		if (rule_match(r, app, data, flow, payload, length, tls, quic, dir, ack)) {
			/* Upload/download SNI patterns are provisional until their
			 * configured directional ACK threshold is reached. */
			if ((app->id == 20 || app->id == 21 || app->id == 31) &&
			    ((r->id & 0xffff) == 0x102 || (r->id & 0xffff) == 0x103) && r->threshold) {
				data->dpi_result = r->id;
				strscpy(flow->hostname, tls, sizeof(flow->hostname));
				return false;
			}
			finish_match(data, r->id);
			return true;
		}
		if (data->dpi_result == r->id && r->threshold && !length && ack &&
		    ((dir == 0 && (r->id & 0xffff) == 0x102) || (dir != 0 && (r->id & 0xffff) == 0x103))) {
			if (++flow->ack_packets >= r->threshold) {
				finish_match(data, r->id); return true;
			}
		}
	}
	return false;
}
static bool ip_match_locked(dpi_match_data_t *data)
{
	struct ip_rule *r;
	list_for_each_entry(r, &ip_rules, list) {
		if (r->uid && r->uid != data->uid) continue;
		if (r->v6 != !!data->tuple.is_ipv6) continue;
		if (r->v6 ? !memcmp(&r->addr.v6, data->tuple.peer_ipv6, sizeof(r->addr.v6)) : r->addr.v4 == data->tuple.peer_ip) {
			finish_match(data, r->stream); return true;
		}
	}
	return false;
}
bool recovered_dpi_ip_match(dpi_match_data_t *data)
{
	bool matched;
	spin_lock_bh(&app_lock); matched = ip_match_locked(data); spin_unlock_bh(&app_lock);
	return matched;
}
static void flow_update(struct flow_state *flow, u32 length, int dir)
{
	u64 now = ktime_get_raw_ns();
	if (!flow->window_start || now - flow->window_start > NSEC_PER_SEC) {
		flow->window_start = now;
		flow->packets = flow->up_packets = flow->down_packets = 0;
	}
	flow->packets++;
	if (dir) { flow->up_packets++; flow->up_bytes += length; }
	else { flow->down_packets++; flow->down_bytes += length; }
}
bool recovered_dpi_stream_match(struct sk_buff *skb, int dir, dpi_match_data_t *data)
{
	struct app_entry *app;
	struct flow_state *flow = (void *)data->recovered_private;
	char tls[128] = {}, quic[128] = {}, *payload;
	u32 length;
	bool ack, matched = false;
	payload = read_payload(skb, data, &length, &ack);
	if (payload && dir) {
		if (data->tuple.protocol == IPPROTO_TCP) tls_hostname(payload, length, tls, sizeof(tls));
		else gquic_hostname(payload, length, quic, sizeof(quic));
	}
	spin_lock_bh(&app_lock);
	app = find_uid(data->uid);
	if (app) {
		flow_update(flow, length, dir);
		matched = configured_match_locked(app, data, flow, payload, length, tls, quic, dir, ack);
	}
	spin_unlock_bh(&app_lock);
	kfree(payload);
	return matched;
}
static int app_match(struct sk_buff *skb, int dir, dpi_match_data_t *data)
{
	struct app_entry *app;
	struct flow_state *flow = (void *)data->recovered_private;
	char tls[128] = {}, quic[128] = {}, *payload;
	u32 length;
	bool ack;
	payload = read_payload(skb, data, &length, &ack);
	if (payload && dir) {
		if (data->tuple.protocol == IPPROTO_TCP) tls_hostname(payload, length, tls, sizeof(tls));
		else gquic_hostname(payload, length, quic, sizeof(quic));
	}
	spin_lock_bh(&app_lock);
	app = find_uid(data->uid);
	if (!app || ip_match_locked(data)) goto out;
	flow_update(flow, length, dir);
	if (app->id == 15 && dir && payload && length >= 22 &&
	    !memcmp(payload, "ww  \x10\xb0\xa4\x80\x81\x02\x1a\x09" "891218518(", 22)) {
		flow->voice_magic = true; data->state = DPI_MATCH_STATE_MATCHING;
	}
	if (configured_match_locked(app, data, flow, payload, length, tls, quic, dir, ack)) goto out;
	if (app->id == 29 && data->tuple.protocol == IPPROTO_TCP) {
		finish_match(data, data->tuple.peer_port == 17500 ? 0x1d0202 : 0x1d0000); goto out;
	}
	if (app->id == 11 && data->tuple.protocol == IPPROTO_UDP && payload && length > 3 &&
	    !memcmp(payload, "\x00\x01\x00", 3)) {
		u64 now = ktime_get_raw_ns();
		if (!flow->magic_packets || now - flow->magic_start >= 500000000) {
			flow->magic_packets = 0; flow->magic_start = now;
		}
		if (++flow->magic_packets >= 3) { finish_match(data, 0xb0101); goto out; }
	}
	if (app->id == 16 && data->tuple.protocol == IPPROTO_UDP && payload && length > 3 &&
	    !(app->scene & 1) && (!memcmp(payload, "\x13\x02\x01", 3) || !memcmp(payload, "\x14\x01\x00", 3))) {
		finish_match(data, 0x100201); goto out;
	}
	if (app->id == 12 && data->tuple.protocol == IPPROTO_UDP && payload && length > 6 &&
	    (u8)payload[0] == 0x90 && (u8)payload[1] >= 0x60 && !payload[2] && (u8)payload[3] <= 10 &&
	    ((dir && (app->scene & 1) && flow->up_packets <= 3) || (!dir && !(app->scene & 1) && flow->down_packets <= 3))) {
		finish_match(data, (app->scene & 1) ? 0xc0103 : 0xc0102); goto out;
	}
	if (data->tuple.peer_port == 53 && app->policy != POLICY_YOUTUBE) {
		finish_match(data, (u64)app->id << 16); goto out;
	}
	switch (app->policy) {
	case POLICY_STUN:
		/* The factory stun_detect checks the UDP payload length and a
		 * nonzero transaction/magic word; it does not enforce RFC5389. */
		if (data->tuple.protocol == IPPROTO_UDP && length > 19 && get_unaligned_be32(payload + 4))
			finish_match(data, ((u64)app->id << 16) | (app->id == 43 ? 0x101 : 0x102));
		else finish_match(data, (u64)app->id << 16);
		break;
	case POLICY_GAME_FINAL:
		finish_match(data, (u64)app->id << 16); break;
	case POLICY_MEETING:
		if (data->tuple.protocol != IPPROTO_UDP) finish_match(data, (u64)app->id << 16);
		break;
	case POLICY_GAME:
		/* Stock port-configured games remain pending on unmatched ports. */
		if (app->id == 48 && data->tuple.protocol != IPPROTO_UDP)
			finish_match(data, (u64)app->id << 16);
		break;
	case POLICY_VOICE:
		if (data->tuple.protocol != IPPROTO_UDP) finish_match(data, (u64)app->id << 16);
		break;
	case POLICY_YOUTUBE:
		/* Stock youtube_match is an eight-byte return-zero function;
		 * server-IP rules provide the actual classification. */
		break;
	case POLICY_MEDIA:
		if ((app->id == 8 && app->scene == 3 && app->entered == 1 && data->tuple.protocol == IPPROTO_UDP) ||
		    ((app->id == 9 || app->id == 10) && app->scene == 2 && app->entered == 1 && data->tuple.protocol == IPPROTO_UDP)) {
			finish_match(data, ((u64)app->id << 16) | (app->id == 8 ? 0x102 : 0x101)); break;
		}
		if ((app->id == 40 || app->id == 41 || app->id == 42 || app->id == 43)) break;
		if (!app->retries) {
			if ((app->id == 52 || app->id == 44) && data->tuple.protocol != IPPROTO_TCP)
				finish_match(data, (u64)app->id << 16);
			break;
		}
		fallthrough;
	case POLICY_RETRY:
		if (app->id == 51 && data->tuple.protocol != IPPROTO_TCP) { finish_match(data, 0x330000); break; }
		if (++data->packet_count >= app->retries) finish_match(data, (u64)app->id << 16);
		break;
	}
out:
	spin_unlock_bh(&app_lock); kfree(payload); return 0;
}
static int acknowledge(Netlink__Proto__RequestMessage *request, char **response, u32 *length)
{
	size_t size;
	char *buf;
	NETLINK_RSP_DATA_DECLARE(reply, request->header->requestid, request->header->eventid, COMM_NETLINK_SUCC);
	size = netlink__proto__response_message__get_packed_size(&reply);
	buf = kmalloc(size, GFP_ATOMIC);
	if (!buf) return COMM_NETLINK_ERR_MEMORY;
	netlink__proto__response_message__pack(&reply, buf);
	*response = buf; *length = size;
	return COMM_NETLINK_SUCC;
}
int recovered_dpi_set_uids(u32 eventid, Netlink__Proto__RequestMessage *request,
			   char **response, u32 *length)
{
	Netlink__Proto__RequestSetDpiUid *uids;
	int i, ret = 0;
	u32 old_uid, uid;
	if (!request || !request->header || request->request_data_case !=
	    NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUSET_SET_DPI_UID || !request->requsetsetdpiuid)
		return COMM_NETLINK_ERR_PARAM;
	uids = request->requsetsetdpiuid;
	mutex_lock(&uid_lock);
	/* Preserve the real factory implementations and their notification hooks. */
	ret |= set_tmgp_sgame_uid(uids->tmgpsgameuid);
	ret |= set_system_uid(uids->logkituid);
	ret |= set_heytap_market_uid(uids->haytapmarketuid);
	for (i = 0; i < APP_COUNT; i++) {
		struct app_entry *app = &apps[i];
		if (app->has_offset != U32_MAX && !*(protobuf_c_boolean *)((u8 *)uids + app->has_offset)) continue;
		uid = *(u32 *)((u8 *)uids + app->uid_offset);
		spin_lock_bh(&app_lock); old_uid = app->uid; spin_unlock_bh(&app_lock);
		if (old_uid == uid) continue;
		if (app->id > 3 && old_uid) dpi_unregister_app_match(old_uid);
		spin_lock_bh(&app_lock); app->uid = uid; spin_unlock_bh(&app_lock);
		if (app->id > 3 && uid) {
			int err = dpi_register_app_match(uid, app_match);
			if (err) { ret = err; spin_lock_bh(&app_lock); app->uid = 0; spin_unlock_bh(&app_lock); }
		}
	}
	mutex_unlock(&uid_lock);
	if (ret) return COMM_NETLINK_FAIL;
	return acknowledge(request, response, length);
}
static int set_scene(u32 eventid, Netlink__Proto__RequestMessage *request,
		     char **response, u32 *length)
{
	struct app_entry *app;
	Netlink__Proto__RequestSetScene *scene;
	if (!request || !request->header || request->request_data_case !=
	    NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_SET_SCENE || !request->requestsetscene)
		return COMM_NETLINK_ERR_PARAM;
	scene = request->requestsetscene;
	spin_lock_bh(&app_lock);
	app = find_uid(scene->uid);
	if (app) { app->scene = scene->scene; app->entered = scene->entertype; }
	spin_unlock_bh(&app_lock);
	return acknowledge(request, response, length);
}
static int parse_number(const char *text, u32 *value)
{
	if (!*text) return 0;
	return kstrtou32(text, 10, value);
}
static int set_character(u32 eventid, Netlink__Proto__RequestMessage *request,
			 char **response, u32 *length)
{
	Netlink__Proto__RequestSetCharater *input;
	struct stream_rule *r, *old, *tmp;
	const char *fields[CHARACTER_FIELDS];
	int i;
	if (!request || !request->header || request->request_data_case !=
	    NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_SET_CHARATER || !request->requestsetcharater)
		return COMM_NETLINK_ERR_PARAM;
	input = request->requestsetcharater;
	if (!find_id(APP_ID(input->streamid))) return COMM_NETLINK_ERR_PARAM;
	fields[TRANSPORT] = input->transportprotocol; fields[PORT] = input->dstport;
	fields[URL] = input->url; fields[HTTP_TYPE] = input->httptype; fields[HTTP_FIELD] = input->httpfield;
	fields[DOWN_THRESHOLD] = input->downpkgth; fields[UP_THRESHOLD] = input->uppkgth;
	fields[UP_MAGIC] = input->uppkgmagic; fields[PACKET_THRESHOLD] = input->pkgth;
	fields[TLS_SNI] = input->tlssni; fields[GQUIC_SNI] = input->gquicsni;
	fields[MIN_LENGTH] = input->pktminlen; fields[MAX_LENGTH] = input->pktmaxlen;
	r = kzalloc(sizeof(*r), GFP_ATOMIC);
	if (!r) return COMM_NETLINK_ERR_MEMORY;
	r->id = input->streamid; r->max_len = 65535;
	for (i = 0; i < CHARACTER_FIELDS; i++) {
		if (!fields[i]) continue;
		if (strnlen(fields[i], CHARACTER_SIZE + 1) > CHARACTER_SIZE) goto invalid;
		strscpy(r->value[i], fields[i], CHARACTER_SIZE);
	}
	if (parse_number(r->value[MIN_LENGTH], &r->min_len) ||
	    parse_number(r->value[MAX_LENGTH], &r->max_len) ||
	    parse_number(r->value[PACKET_THRESHOLD], &r->threshold) ||
	    parse_number(r->value[UP_THRESHOLD], &r->up_threshold) ||
	    parse_number(r->value[DOWN_THRESHOLD], &r->down_threshold) || r->min_len > r->max_len)
		goto invalid;
	if (r->value[UP_MAGIC][0]) {
		i = strlen(r->value[UP_MAGIC]);
		if ((i & 1) || i / 2 > sizeof(r->magic)) goto invalid;
		r->magic_len = i / 2;
		if (hex2bin(r->magic, r->value[UP_MAGIC], r->magic_len)) goto invalid;
	}
	spin_lock_bh(&app_lock);
	list_for_each_entry_safe(old, tmp, &stream_rules, list) {
		if (old->id == r->id) { list_del(&old->list); kfree(old); rule_count--; }
	}
	if (rule_count >= 256) { spin_unlock_bh(&app_lock); kfree(r); return COMM_NETLINK_ERR_MEMORY; }
	list_add_tail(&r->list, &stream_rules); rule_count++;
	spin_unlock_bh(&app_lock);
	return acknowledge(request, response, length);
invalid:
	kfree(r); return COMM_NETLINK_ERR_PARAM;
}
static void free_ip_list(struct list_head *list)
{
	struct ip_rule *r, *tmp;
	list_for_each_entry_safe(r, tmp, list, list) { list_del(&r->list); kfree(r); }
}
static int set_addresses(u32 eventid, Netlink__Proto__RequestMessage *request,
			 char **response, u32 *length)
{
	Netlink__Proto__RequestSetStreamIdIpAddr *input;
	struct ip_rule *r, *tmp;
	LIST_HEAD(new_rules);
	u32 i, n;
	if (!request || !request->header || request->request_data_case !=
	    NETLINK__PROTO__REQUEST_MESSAGE__REQUEST_DATA_REQUEST_SET_STREAM_ID_IP_ADDR || !request->requestsetstreamidipaddr)
		return COMM_NETLINK_ERR_PARAM;
	input = request->requestsetstreamidipaddr;
	if (input->n_ipaddr > IP_LIMIT || input->n_ipv6addr > IP_LIMIT ||
	    input->n_ipaddr + input->n_ipv6addr > IP_LIMIT ||
	    (input->n_ipaddr && !input->ipaddr) || (input->n_ipv6addr && !input->ipv6addr)) return COMM_NETLINK_ERR_PARAM;
	n = input->n_ipaddr + input->n_ipv6addr;
	for (i = 0; i < n; i++) {
		r = kzalloc(sizeof(*r), GFP_ATOMIC);
		if (!r) { free_ip_list(&new_rules); return COMM_NETLINK_ERR_MEMORY; }
		r->uid = input->has_uid ? input->uid : 0; r->stream = input->streamid;
		if (i < input->n_ipaddr) r->addr.v4 = input->ipaddr[i];
		else {
			r->v6 = true;
			if (!input->ipv6addr[i - input->n_ipaddr] ||
			    !in6_pton(input->ipv6addr[i - input->n_ipaddr], -1, r->addr.v6.s6_addr, -1, NULL)) {
				kfree(r); free_ip_list(&new_rules); return COMM_NETLINK_ERR_PARAM;
			}
		}
		list_add_tail(&r->list, &new_rules);
	}
	spin_lock_bh(&app_lock);
	list_for_each_entry_safe(r, tmp, &ip_rules, list) {
		if (r->stream == input->streamid) { list_del(&r->list); kfree(r); ip_count--; }
	}
	if (ip_count + n > IP_LIMIT) { spin_unlock_bh(&app_lock); free_ip_list(&new_rules); return COMM_NETLINK_ERR_MEMORY; }
	list_splice_tail(&new_rules, &ip_rules); ip_count += n;
	spin_unlock_bh(&app_lock);
	return acknowledge(request, response, length);
}
static void free_response(void *response)
{
	kfree(response);
}
int recovered_dpi_apps_init(void)
{
	int ret;
	ret = register_netlink_request(16, set_scene, free_response);
	if (ret) return ret;
	ret = register_netlink_request(17, set_character, free_response);
	if (ret) goto scene;
	ret = register_netlink_request(104, set_addresses, free_response);
	if (!ret) return 0;
	unregister_netlink_request(17);
scene:
	unregister_netlink_request(16); return ret;
}
void recovered_dpi_apps_fini(void)
{
	struct stream_rule *r, *tmp;
	int i;
	unregister_netlink_request(104); unregister_netlink_request(17); unregister_netlink_request(16);
	mutex_lock(&uid_lock);
	for (i = 0; i < APP_COUNT; i++) if (apps[i].id > 3 && apps[i].uid) {
		dpi_unregister_app_match(apps[i].uid); apps[i].uid = 0;
	}
	mutex_unlock(&uid_lock);
	spin_lock_bh(&app_lock);
	list_for_each_entry_safe(r, tmp, &stream_rules, list) { list_del(&r->list); kfree(r); }
	free_ip_list(&ip_rules); rule_count = ip_count = 0;
	spin_unlock_bh(&app_lock);
}
