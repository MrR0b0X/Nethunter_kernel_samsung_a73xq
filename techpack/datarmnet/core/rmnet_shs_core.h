/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RMNET_SHS_CORE_H_
#define _RMNET_SHS_CORE_H_

struct rmnet_port;

#if IS_ENABLED(CONFIG_RMNET_SHS)
bool rmnet_shs_active(void);
void rmnet_shs_vnd_up(struct net_device *dev, struct rmnet_port *port);
void rmnet_shs_vnd_down(struct net_device *dev);
void rmnet_shs_port_exit(struct rmnet_port *port);
bool rmnet_shs_ingress(struct sk_buff *skb);
void rmnet_shs_marker(struct rmnet_port *port, bool start, u32 seq, u32 packets);
void rmnet_shs_powersave(struct rmnet_port *port);
#else
static inline void rmnet_shs_vnd_up(struct net_device *dev, struct rmnet_port *port) {}
static inline void rmnet_shs_vnd_down(struct net_device *dev) {}
static inline void rmnet_shs_port_exit(struct rmnet_port *port) {}
static inline bool rmnet_shs_ingress(struct sk_buff *skb) { return false; }
static inline void rmnet_shs_marker(struct rmnet_port *port, bool start, u32 seq, u32 packets) {}
static inline void rmnet_shs_powersave(struct rmnet_port *port) {}
#endif

#endif
