// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm WDA power save, using the LAHAINA QMI service definitions.
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/jiffies.h>
#include <linux/rtnetlink.h>
#include <linux/workqueue.h>
#include "rmnet_config.h"
#include "rmnet_private.h"
#include "rmnet_qmi.h"
#include "rmnet_shs_core.h"

#define WDA_SERVICE		0x1a
#define WDA_VERSION		1
#define WDA_CONFIG		0x2d
#define WDA_MODE		0x2e
#define WDA_CONFIG_REQ_LEN	18
#define WDA_CONFIG_RESP_LEN	14
#define WDA_MODE_REQ_LEN	4
#define WDA_FLOW_CONTROL	BIT(1)
#define WDA_ALL_FEATURES	INT_MAX

struct rmnet_wda {
	struct rmnet_port *port;
	struct qmi_handle qmi;
	struct delayed_work work;
	struct sockaddr_qrtr server;
	/* Protect service identity and modem power state across work and QRTR. */
	spinlock_t lock;
	atomic_t traffic;
	int last_traffic;
	u64 last_markers;
	u32 generation;
	u32 ep_type;
	u32 iface;
	bool configured;
	bool sleeping;
	bool stopping;
};

struct wda_config_request {
	struct data_ep_id_type_v01 endpoint;
	u8 features_valid;
	s32 features;
};

struct wda_config_response {
	struct qmi_response_type_v01 result;
	u8 features_valid;
	s32 features;
};

static const struct qmi_elem_info wda_config_req_ei[] = {
	{
		.data_type = QMI_STRUCT,
		.elem_len = 1,
		.elem_size = sizeof(struct data_ep_id_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type = 0x01,
		.offset = offsetof(struct wda_config_request, endpoint),
		.ei_array = data_ep_id_type_v01_ei,
	}, {
		.data_type = QMI_OPT_FLAG,
		.elem_len = 1,
		.elem_size = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct wda_config_request, features_valid),
	}, {
		.data_type = QMI_SIGNED_4_BYTE_ENUM,
		.elem_len = 1,
		.elem_size = sizeof(s32),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct wda_config_request, features),
	}, {}
};

static const struct qmi_elem_info wda_config_resp_ei[] = {
	{
		.data_type = QMI_STRUCT,
		.elem_len = 1,
		.elem_size = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type = 0x02,
		.offset = offsetof(struct wda_config_response, result),
		.ei_array = qmi_response_type_v01_ei,
	}, {
		.data_type = QMI_OPT_FLAG,
		.elem_len = 1,
		.elem_size = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct wda_config_response, features_valid),
	}, {
		.data_type = QMI_SIGNED_4_BYTE_ENUM,
		.elem_len = 1,
		.elem_size = sizeof(s32),
		.array_type = NO_ARRAY,
		.tlv_type = 0x10,
		.offset = offsetof(struct wda_config_response, features),
	}, {}
};

static const struct qmi_elem_info wda_mode_req_ei[] = {
	{
		.data_type = QMI_UNSIGNED_1_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type = 0x01,
	}, {}
};

static const struct qmi_elem_info wda_mode_resp_ei[] = {
	{
		.data_type = QMI_STRUCT,
		.elem_len = 1,
		.elem_size = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type = 0x02,
		.ei_array = qmi_response_type_v01_ei,
	}, {}
};

static int wda_set_config(struct rmnet_wda *wda, struct sockaddr_qrtr *server)
{
	const struct wda_config_request request = {
		.endpoint = { .ep_type = wda->ep_type, .iface_id = wda->iface },
		.features_valid = 1,
		.features = READ_ONCE(wda->port->data_format) & RMNET_INGRESS_FORMAT_DL_MARKER_V2 ?
			    WDA_ALL_FEATURES : WDA_FLOW_CONTROL,
	};
	struct wda_config_response response = {};
	int ret;

	ret = rmnet_qmi_request(&wda->qmi, server, WDA_CONFIG, WDA_CONFIG_REQ_LEN,
				wda_config_req_ei, &request, wda_config_resp_ei, &response.result);
	if (ret)
		return ret;
	if (response.features_valid && !(response.features & WDA_FLOW_CONTROL))
		return -EOPNOTSUPP;
	return 0;
}

static int wda_set_mode(struct rmnet_wda *wda, struct sockaddr_qrtr *server, bool enable)
{
	struct qmi_response_type_v01 response;
	u8 request = enable;

	return rmnet_qmi_request(&wda->qmi, server, WDA_MODE, WDA_MODE_REQ_LEN,
				 wda_mode_req_ei, &request, wda_mode_resp_ei, &response);
}

static void wda_check_traffic(struct work_struct *work)
{
	struct rmnet_wda *wda = container_of(to_delayed_work(work), struct rmnet_wda, work);
	struct rmnet_port *port = wda->port;
	unsigned long interval = max(1UL, msecs_to_jiffies(READ_ONCE(port->wda_interval)));
	struct sockaddr_qrtr server;
	bool configure, sleep, change_mode;
	u32 generation;
	u64 markers;
	int traffic, ret = 0;

	scoped_guard(spinlock_bh, &wda->lock) {
		if (wda->stopping || !wda->server.sq_port)
			return;
		server = wda->server;
		generation = wda->generation;
		configure = !wda->configured;
		sleep = !wda->sleeping;
		traffic = atomic_read(&wda->traffic);
		markers = atomic64_read(&port->dl_marker.starts);
		change_mode = !configure && (!sleep ||
			      (traffic == wda->last_traffic &&
			       (markers != wda->last_markers || rmnet_dfc_flows_enabled(port))));
		wda->last_traffic = traffic;
		wda->last_markers = markers;
	}

	if (configure)
		ret = wda_set_config(wda, &server);
	else if (change_mode)
		ret = wda_set_mode(wda, &server, sleep);

	guard(spinlock_bh)(&wda->lock);
	if (generation != wda->generation)
		return;

	if (!ret) {
		if (configure) {
			wda->configured = true;
		} else if (change_mode) {
			WRITE_ONCE(wda->sleeping, sleep);
			rmnet_dfc_powersave(port, sleep);
			rmnet_shs_powersave(port);
		}
	} else {
		netdev_dbg(port->dev, "WDA power save request failed: %d\n", ret);
	}

	if (wda->stopping || ret == -EOPNOTSUPP)
		return;
	if (!wda->sleeping || ret)
		mod_delayed_work(system_wq, &wda->work, interval);
	else if (traffic != atomic_read(&wda->traffic) ||
		 markers != atomic64_read(&port->dl_marker.starts))
		mod_delayed_work(system_wq, &wda->work, 0);
}

static void wda_reset_server(struct rmnet_wda *wda)
{
	wda->generation++;
	wda->server.sq_port = 0;
	wda->configured = false;
	if (wda->sleeping) {
		WRITE_ONCE(wda->sleeping, false);
		rmnet_dfc_powersave(wda->port, false);
		rmnet_shs_powersave(wda->port);
	}
}

static int wda_new_server(struct qmi_handle *qmi, struct qmi_service *service)
{
	struct rmnet_wda *wda = container_of(qmi, struct rmnet_wda, qmi);

	guard(spinlock_bh)(&wda->lock);
	if (wda->stopping)
		return -ENODEV;

	wda_reset_server(wda);
	wda->server.sq_family = AF_QIPCRTR;
	wda->server.sq_node = service->node;
	wda->server.sq_port = service->port;
	mod_delayed_work(system_wq, &wda->work, 0);
	return 0;
}

static void wda_del_server(struct qmi_handle *qmi, struct qmi_service *service)
{
	struct rmnet_wda *wda = container_of(qmi, struct rmnet_wda, qmi);

	guard(spinlock_bh)(&wda->lock);
	if (wda->server.sq_node == service->node && wda->server.sq_port == service->port)
		wda_reset_server(wda);
}

static const struct qmi_ops wda_qmi_ops = {
	.new_server = wda_new_server,
	.del_server = wda_del_server,
};

int rmnet_wda_start(struct rmnet_port *port, u32 ep_type, u32 iface)
{
	struct rmnet_wda *wda;
	int ret;

	ASSERT_RTNL();
	if (rtnl_dereference(port->wda))
		return 0;

	wda = kzalloc_obj(*wda);
	if (!wda)
		return -ENOMEM;
	wda->port = port;
	wda->ep_type = ep_type;
	wda->iface = iface;
	spin_lock_init(&wda->lock);
	atomic_set(&wda->traffic, 0);
	INIT_DELAYED_WORK(&wda->work, wda_check_traffic);

	ret = qmi_handle_init(&wda->qmi, WDA_CONFIG_RESP_LEN, &wda_qmi_ops, NULL);
	if (ret)
		goto free;
	ret = qmi_add_lookup(&wda->qmi, WDA_SERVICE, WDA_VERSION, 0);
	if (ret) {
		qmi_handle_release(&wda->qmi);
		goto free;
	}
	rcu_assign_pointer(port->wda, wda);
	return 0;

free:
	kfree(wda);
	return ret;
}

void rmnet_wda_stop(struct rmnet_port *port)
{
	struct rmnet_wda *wda = rtnl_dereference(port->wda);
	struct sockaddr_qrtr server = {};

	if (!wda)
		return;

	RCU_INIT_POINTER(port->wda, NULL);
	scoped_guard(spinlock_bh, &wda->lock)
		wda->stopping = true;

	cancel_delayed_work_sync(&wda->work);
	scoped_guard(spinlock_bh, &wda->lock) {
		if (wda->sleeping)
			server = wda->server;
		wda_reset_server(wda);
	}
	if (server.sq_port)
		wda_set_mode(wda, &server, false);

	qmi_handle_release(&wda->qmi);
	synchronize_rcu();
	kfree(wda);
}

void rmnet_wda_activity(struct rmnet_port *port, bool data)
{
	struct rmnet_wda *wda;

	guard(rcu)();
	wda = rcu_dereference(port->wda);
	if (!wda)
		return;

	if (data)
		atomic_inc(&wda->traffic);
	if (READ_ONCE(wda->sleeping)) {
		guard(spinlock_bh)(&wda->lock);
		if (wda->sleeping && !wda->stopping)
			mod_delayed_work(system_wq, &wda->work, 0);
	}
}
