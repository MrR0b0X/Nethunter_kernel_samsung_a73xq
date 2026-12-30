/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RMNET_DFC_H
#define _RMNET_DFC_H

#include <linux/netdevice.h>

#define RMNET_DFC_CLIENTS	2
#define RMNET_DFC_QUEUES		16
#define RMNET_DFC_ACK_OFFSET	(RMNET_DFC_QUEUES - 1)
#define RMNET_DFC_TX_QUEUES	(RMNET_DFC_QUEUES + RMNET_DFC_ACK_OFFSET)

struct rmnet_port;
struct tcmsg;

#if IS_ENABLED(CONFIG_RMNET_DFC)
struct rmnet_dfc_client *
rmnet_dfc_qmi_start(struct rmnet_port *port, u32 instance, u32 ep_type, u32 iface);
void rmnet_dfc_qmi_stop(struct rmnet_dfc_client *client);
void rmnet_dfc_qmi_requery(struct rmnet_dfc_client *client);

void rmnet_dfc_session(struct rmnet_port *port, bool up);
void rmnet_dfc_grant(struct rmnet_port *port, u8 mux_id, u8 bearer_id,
		     u32 bytes, u16 seq, bool ack, u32 ancillary, bool queried);
void rmnet_dfc_tx_status(struct rmnet_port *port, u8 mux_id, u8 bearer_id, bool enabled);
void rmnet_dfc_port_init(struct rmnet_port *port);
void rmnet_dfc_port_exit(struct rmnet_port *port);
int rmnet_dfc_vnd_init(struct net_device *dev);
void rmnet_dfc_vnd_uninit(struct net_device *dev);
int rmnet_dfc_changelink(struct net_device *dev, struct rmnet_port *port,
			 const struct tcmsg *tcm, struct netlink_ext_ack *extack);
u16 rmnet_dfc_select_queue(struct net_device *dev, struct sk_buff *skb,
			   struct net_device *sb_dev);
netdev_tx_t rmnet_dfc_start_xmit(struct sk_buff *skb, struct net_device *dev);
bool rmnet_dfc_flows_enabled(struct rmnet_port *port);
void rmnet_dfc_powersave(struct rmnet_port *port, bool enabled);
int rmnet_wda_start(struct rmnet_port *port, u32 ep_type, u32 iface);
void rmnet_wda_stop(struct rmnet_port *port);
void rmnet_wda_activity(struct rmnet_port *port, bool data);
#else
static inline void rmnet_wda_activity(struct rmnet_port *port, bool data) {}
static inline void rmnet_dfc_port_init(struct rmnet_port *port) {}
static inline void rmnet_dfc_port_exit(struct rmnet_port *port) {}
static inline int rmnet_dfc_vnd_init(struct net_device *dev) { return 0; }
static inline void rmnet_dfc_vnd_uninit(struct net_device *dev) {}
static inline int rmnet_dfc_changelink(struct net_device *dev, struct rmnet_port *port,
				       const struct tcmsg *tcm,
				       struct netlink_ext_ack *extack)
{
	return -EOPNOTSUPP;
}
#endif

#endif
