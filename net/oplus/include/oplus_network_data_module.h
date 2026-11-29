/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _OPLUS_NETWORK_DATA_MODULE_H
#define _OPLUS_NETWORK_DATA_MODULE_H

#include <linux/types.h>
#include <linux/slab.h>

/* ---- minimal protobuf-c runtime (as used by the DDK) -------------------- */
struct ProtobufCMessageDescriptor;

typedef struct ProtobufCMessage {
	const struct ProtobufCMessageDescriptor *descriptor;
	unsigned int n_unknown_fields;
	void *unknown_fields;
} ProtobufCMessage;

/* ---- generic-netlink request/notify plumbing (data_module) -------------- */
/*
 * A leaf module registers a handler for a request command id. The handler's
 * second argument is the decoded NetlinkProtoRequestMessage (below); it
 * returns 0 on success (3 = bad request, 4 = no memory, as the leaf modules
 * use them) and may hand back a packed ResponseMessage in out_buf/out_len,
 * which data_module frees through the registered free_fn. notify serialises
 * a packed message buffer back to userspace listeners.
 */
typedef struct Netlink__Proto__RequestMessage NetlinkProtoRequestMessage;

typedef int (*netlink_request_handler_t)(u32 cmd, NetlinkProtoRequestMessage *req,
					 char **out_buf, u32 *out_len);
typedef void (*netlink_request_free_t)(void *data);

extern int register_netlink_request(int cmd,
				     netlink_request_handler_t handler,
				     netlink_request_free_t free_fn);
extern int unregister_netlink_request(int cmd);
extern int notify_netlink_event(void *buf, int len);

/* ---- shared notify envelope -------------------------------------------- */
extern const struct ProtobufCMessageDescriptor
	netlink__proto__notify_message__descriptor;
extern const struct ProtobufCMessageDescriptor
	netlink__proto__message_header__descriptor;

/*
 * NetlinkProtoMessageHeader: identifies the payload kind carried by a
 * NetlinkProtoNotifyMessage. `type` is the module's event id (e.g. 1001 for
 * sk_predict). Layout follows data_module's descriptor: every leaf module
 * carries a 0x28-byte header template in .rodata (base 0x18 + three u32
 * fields), so the struct must be that size or pack() reads past it.
 */
typedef struct {
	ProtobufCMessage base;
	uint32_t _pad24;
	uint32_t type;
	uint32_t _pad32;
	uint32_t _pad36;
} NetlinkProtoMessageHeader;

size_t netlink__proto__notify_message__get_packed_size(const void *msg);
size_t netlink__proto__notify_message__pack(const void *msg, uint8_t *out);

/*
 * Request/response envelope (0x30 bytes, from the leaf modules' accesses):
 * the oneof payload_case at +0x20 selects the sub-message at +0x28, whose
 * own fields start after its 0x18-byte ProtobufCMessage base.
 */
struct Netlink__Proto__RequestMessage {
	ProtobufCMessage base;
	NetlinkProtoMessageHeader *header;
	uint32_t payload_case;
	void *payload;
};
typedef NetlinkProtoRequestMessage NetlinkProtoResponseMessage;

extern const struct ProtobufCMessageDescriptor
	netlink__proto__response_message__descriptor;
size_t netlink__proto__response_message__get_packed_size(const void *msg);
size_t netlink__proto__response_message__pack(const void *msg, uint8_t *out);

/*
 * The acknowledgement every request handler that answers sends (fast_bwe,
 * snapshot, dns_optimizer): an empty ResponseMessage whose header echoes the
 * request header's first two fields. Returns 0, or 4 when out of memory.
 */
static inline int oplus_netlink_ack(const NetlinkProtoRequestMessage *req,
				    char **out_buf, u32 *out_len)
{
	NetlinkProtoMessageHeader header = {
		.base = { .descriptor = &netlink__proto__message_header__descriptor },
		._pad24 = req->header->_pad24,
		.type = req->header->type,
	};
	NetlinkProtoResponseMessage resp = {
		.base = { .descriptor = &netlink__proto__response_message__descriptor },
		.header = &header,
	};
	size_t len = netlink__proto__response_message__get_packed_size(&resp);
	void *buf = kmalloc(len, GFP_ATOMIC);

	if (!buf)
		return 4;
	netlink__proto__response_message__pack(&resp, buf);
	*out_buf = buf;
	*out_len = (int)len;
	return 0;
}

#endif /* _OPLUS_NETWORK_DATA_MODULE_H */
