/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINKPOWER_PROTO_H
#define _LINKPOWER_PROTO_H
#include <linux/slab.h>
#include "netlink_api.h"
static inline int linkpower_response(Netlink__Proto__RequestMessage *request,
		char **data, u32 *length)
{
	Netlink__Proto__ResponseMessage response = NETLINK__PROTO__RESPONSE_MESSAGE__INIT;
	Netlink__Proto__MessageHeader header = NETLINK__PROTO__MESSAGE_HEADER__INIT;
	size_t size;
	if (!request || !request->header || !data || !length)
		return COMM_NETLINK_ERR_PARAM;
	header.requestid = request->header->requestid;
	header.eventid = request->header->eventid;
	response.header = &header;
	size = netlink__proto__response_message__get_packed_size(&response);
	*data = kmalloc(size, GFP_ATOMIC);
	if (!*data)
		return COMM_NETLINK_ERR_MEMORY;
	*length = netlink__proto__response_message__pack(&response, *data);
	return COMM_NETLINK_SUCC;
}
static inline int linkpower_notify(Netlink__Proto__NotifyMessage *message)
{
	size_t size = netlink__proto__notify_message__get_packed_size(message);
	char *data = kmalloc(size, GFP_ATOMIC);
	int ret;
	if (!data)
		return -ENOMEM;
	size = netlink__proto__notify_message__pack(message, data);
	ret = notify_netlink_event(data, size);
	kfree(data);
	return ret;
}
static inline void linkpower_data_free(void *data) { kfree(data); }
#endif
