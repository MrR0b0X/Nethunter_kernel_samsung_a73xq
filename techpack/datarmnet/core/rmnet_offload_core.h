/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RMNET_OFFLOAD_CORE_H_
#define _RMNET_OFFLOAD_CORE_H_

struct rmnet_port;

#if IS_ENABLED(CONFIG_RMNET_OFFLOAD)
void rmnet_offload_vnd_up(struct net_device *dev, struct rmnet_port *port);
void rmnet_offload_vnd_down(struct net_device *dev);
void rmnet_offload_port_exit(struct rmnet_port *port);
bool rmnet_offload_ingress(struct sk_buff *skb, struct rmnet_port *port);
void rmnet_offload_chain_end(struct rmnet_port *port);
void rmnet_offload_marker(struct rmnet_port *port, bool start, u32 seq, u32 packets);
#else
static inline void rmnet_offload_vnd_up(struct net_device *dev, struct rmnet_port *port) {}
static inline void rmnet_offload_vnd_down(struct net_device *dev) {}
static inline void rmnet_offload_port_exit(struct rmnet_port *port) {}
static inline bool rmnet_offload_ingress(struct sk_buff *skb, struct rmnet_port *port)
{
	return false;
}
static inline void rmnet_offload_chain_end(struct rmnet_port *port) {}
static inline void rmnet_offload_marker(struct rmnet_port *port, bool start, u32 seq, u32 packets) {}
#endif

#endif
