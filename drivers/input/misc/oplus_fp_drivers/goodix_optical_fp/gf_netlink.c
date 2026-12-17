// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <net/netlink.h>
#include <net/sock.h>

#include "gf_spi.h"

#define MAX_MSGSIZE 32

static u32 portid;
static struct sock *nl_sk;

void sendnlmsg(char *msg)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	u32 dest = READ_ONCE(portid);

	if (!msg || !nl_sk || !dest)
		return;
	skb = nlmsg_new(MAX_MSGSIZE, GFP_KERNEL);
	if (!skb)
		return;
	nlh = nlmsg_put(skb, 0, 0, 0, MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}

	memset(nlmsg_data(nlh), 0, MAX_MSGSIZE);
	*(char *)nlmsg_data(nlh) = *msg;
	netlink_unicast(nl_sk, skb, dest, MSG_DONTWAIT);
}

static void nl_data_ready(struct sk_buff *skb)
{
	if (nlmsg_ok(nlmsg_hdr(skb), skb->len))
		WRITE_ONCE(portid, NETLINK_CB(skb).portid);
}

int netlink_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = nl_data_ready,
	};

	nl_sk = netlink_kernel_create(&init_net, NETLINK_TEST, &cfg);
	return nl_sk ? 0 : -ENOMEM;
}

void netlink_exit(void)
{
	netlink_kernel_release(nl_sk);
	nl_sk = NULL;
}
