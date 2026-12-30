// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm RMNET dynamic flow-control QMI client.
 * Copyright (c) 2019-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include "rmnet_dfc.h"
#include "rmnet_dfc_qmi_messages.h"

#define DFC_QMI_RX_LEN	1024

struct rmnet_dfc_client {
	struct rmnet_port *port;
	struct qmi_handle qmi;
	struct work_struct bind_work;
	struct work_struct query_work;
	struct sockaddr_qrtr address;
	spinlock_t lock;
	u32 generation;
	u32 ep_type;
	u32 iface;
	bool accepting;
	bool connected;
	bool stopping;
};

static bool dfc_qmi_matches(struct rmnet_dfc_client *client, const struct sockaddr_qrtr *sq)
{
	return client->address.sq_port == sq->sq_port && client->address.sq_node == sq->sq_node;
}

static void dfc_qmi_disconnect(struct rmnet_dfc_client *client)
{
	client->generation++;
	client->address.sq_port = 0;
	client->accepting = false;
	if (client->connected) {
		client->connected = false;
		rmnet_dfc_session(client->port, false);
	}
}

const struct qmi_elem_info data_ep_id_type_v01_ei[] = {
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(enum data_ep_type_enum_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct data_ep_id_type_v01,
					   ep_type),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_UNSIGNED_4_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u32),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct data_ep_id_type_v01,
					   iface_id),
		.ei_array	= NULL,
	},
	{
		.data_type	= QMI_EOTI,
		.elem_len	= 0,
		.elem_size	= 0,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= 0,
		.ei_array	= NULL,
	},
};

int rmnet_qmi_request(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
		      unsigned int id, size_t len, const struct qmi_elem_info *req_ei,
		      const void *req, const struct qmi_elem_info *resp_ei,
		      struct qmi_response_type_v01 *resp)
{
	struct qmi_txn txn;
	int ret;

	ret = qmi_txn_init(qmi, &txn, resp_ei, resp);
	if (ret < 0)
		return ret;

	ret = qmi_send_request(qmi, sq, &txn, id, len, req_ei, req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, msecs_to_jiffies(1000));
	if (ret < 0)
		return ret;
	return resp->result == QMI_RESULT_SUCCESS_V01 ? 0 : -EREMOTEIO;
}

static void dfc_qmi_query(struct rmnet_dfc_client *client, struct sockaddr_qrtr *sq,
			  u32 generation)
{
	struct dfc_get_flow_status_resp_msg_v01 *rsp __free(kfree) = NULL;
	const struct dfc_get_flow_status_req_msg_v01 req = {};
	unsigned int i;
	int ret;

	rsp = kzalloc_obj(*rsp);
	if (!rsp)
		return;

	ret = rmnet_qmi_request(&client->qmi, sq, QMI_DFC_GET_FLOW_STATUS_REQ_V01,
			      QMI_DFC_GET_FLOW_STATUS_REQ_V01_MAX_MSG_LEN,
			      dfc_get_flow_status_req_msg_v01_ei, &req,
			      dfc_get_flow_status_resp_msg_v01_ei, &rsp->resp);
	if (ret || !rsp->flow_status_valid || rsp->flow_status_len > ARRAY_SIZE(rsp->flow_status))
		return;

	guard(spinlock_bh)(&client->lock);
	if (client->stopping || generation != client->generation)
		return;

	for (i = 0; i < rsp->flow_status_len; i++) {
		const struct dfc_flow_status_info_type_v01 *flow = &rsp->flow_status[i];

		rmnet_dfc_grant(client->port, flow->mux_id, flow->bearer_id, flow->num_bytes,
				 flow->seq_num, false, 0, true);
	}
}

static void dfc_qmi_query_work(struct work_struct *work)
{
	struct rmnet_dfc_client *client = container_of(work, struct rmnet_dfc_client, query_work);
	struct sockaddr_qrtr address;
	u32 generation;

	scoped_guard(spinlock_bh, &client->lock) {
		if (client->stopping || !client->connected)
			return;
		address = client->address;
		generation = client->generation;
	}
	dfc_qmi_query(client, &address, generation);
}

void rmnet_dfc_qmi_requery(struct rmnet_dfc_client *client)
{
	schedule_work(&client->query_work);
}

static void dfc_qmi_bind_work(struct work_struct *work)
{
	struct rmnet_dfc_client *client = container_of(work, struct rmnet_dfc_client, bind_work);
	struct dfc_bind_client_req_msg_v01 bind = {
		.ep_id_valid = 1,
		.ep_id = { .ep_type = client->ep_type, .iface_id = client->iface },
	};
	struct dfc_indication_register_req_msg_v01 ind = {
		.report_flow_status_valid = 1,
		.report_flow_status = 1,
		.report_tx_link_status_valid = 1,
		.report_tx_link_status = 1,
	};
	struct qmi_response_type_v01 response;
	struct sockaddr_qrtr sq;
	u32 generation;
	int ret;

	scoped_guard(spinlock_bh, &client->lock) {
		if (client->stopping || !client->address.sq_port)
			return;
		sq = client->address;
		generation = client->generation;
	}

	ret = rmnet_qmi_request(&client->qmi, &sq, QMI_DFC_BIND_CLIENT_REQ_V01,
			      QMI_DFC_BIND_CLIENT_REQ_V01_MAX_MSG_LEN,
			      dfc_bind_client_req_msg_v01_ei, &bind,
			      dfc_bind_client_resp_msg_v01_ei, &response);
	if (ret)
		goto report;

	scoped_guard(spinlock_bh, &client->lock) {
		if (client->stopping || generation != client->generation)
			return;
		client->accepting = true;
	}

	ret = rmnet_qmi_request(&client->qmi, &sq, QMI_DFC_INDICATION_REGISTER_REQ_V01,
			      QMI_DFC_INDICATION_REGISTER_REQ_V01_MAX_MSG_LEN,
			      dfc_indication_register_req_msg_v01_ei, &ind,
			      dfc_indication_register_resp_msg_v01_ei, &response);

	scoped_guard(spinlock_bh, &client->lock) {
		if (client->stopping || generation != client->generation)
			return;
		if (ret) {
			client->accepting = false;
		} else if (!client->connected) {
			client->connected = true;
			rmnet_dfc_session(client->port, true);
		}
	}

	if (!ret)
		dfc_qmi_query(client, &sq, generation);

report:
	if (ret)
		pr_debug("rmnet DFC: modem registration failed: %d\n", ret);
}

static int dfc_qmi_server_arrive(struct qmi_handle *qmi, struct qmi_service *service)
{
	struct rmnet_dfc_client *client = container_of(qmi, struct rmnet_dfc_client, qmi);

	guard(spinlock_bh)(&client->lock);
	if (client->stopping)
		return -ENODEV;

	dfc_qmi_disconnect(client);
	client->address = (struct sockaddr_qrtr) {
		.sq_family = AF_QIPCRTR,
		.sq_node = service->node,
		.sq_port = service->port,
	};
	schedule_work(&client->bind_work);
	return 0;
}

static void dfc_qmi_server_exit(struct qmi_handle *qmi, struct qmi_service *service)
{
	struct rmnet_dfc_client *client = container_of(qmi, struct rmnet_dfc_client, qmi);

	guard(spinlock_bh)(&client->lock);
	if (client->address.sq_node == service->node && client->address.sq_port == service->port)
		dfc_qmi_disconnect(client);
}

static const struct qmi_ops dfc_qmi_ops = {
	.new_server = dfc_qmi_server_arrive,
	.del_server = dfc_qmi_server_exit,
};

static void dfc_qmi_flow_status(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
				struct qmi_txn *txn, const void *decoded)
{
	struct rmnet_dfc_client *client = container_of(qmi, struct rmnet_dfc_client, qmi);
	const struct dfc_flow_status_ind_msg_v01 *ind = decoded;
	unsigned int i, j;

	if (!ind->flow_status_valid || ind->flow_status_len > ARRAY_SIZE(ind->flow_status) ||
	    (ind->ancillary_info_valid && ind->ancillary_info_len > ARRAY_SIZE(ind->ancillary_info)))
		return;

	guard(spinlock_bh)(&client->lock);
	if (!client->accepting || !dfc_qmi_matches(client, sq))
		return;

	for (i = 0; i < ind->flow_status_len; i++) {
		const struct dfc_flow_status_info_type_v01 *flow = &ind->flow_status[i];
		u32 ancillary = 0;

		if (ind->ancillary_info_valid) {
			for (j = 0; j < ind->ancillary_info_len; j++) {
				const struct dfc_ancillary_info_type_v01 *ai = &ind->ancillary_info[j];

				if (ai->mux_id == flow->mux_id && ai->bearer_id == flow->bearer_id) {
					ancillary = ai->reserved;
					break;
				}
			}
		}
		rmnet_dfc_grant(client->port, flow->mux_id, flow->bearer_id, flow->num_bytes,
				 flow->seq_num, ind->eod_ack_reqd_valid && ind->eod_ack_reqd,
				 ancillary, false);
	}
}

static void dfc_qmi_tx_status(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			      struct qmi_txn *txn, const void *decoded)
{
	struct rmnet_dfc_client *client = container_of(qmi, struct rmnet_dfc_client, qmi);
	const struct dfc_tx_link_status_ind_msg_v01 *ind = decoded;
	unsigned int i;

	if (!ind->bearer_info_valid || ind->bearer_info_len > ARRAY_SIZE(ind->bearer_info))
		return;

	guard(spinlock_bh)(&client->lock);
	if (!client->accepting || !dfc_qmi_matches(client, sq))
		return;

	for (i = 0; i < ind->bearer_info_len; i++) {
		const struct dfc_bearer_info_type_v01 *bearer = &ind->bearer_info[i];

		rmnet_dfc_tx_status(client->port, bearer->mux_id, bearer->bearer_id, ind->tx_status);
	}
}

static const struct qmi_msg_handler dfc_qmi_handlers[] = {
	{
		.type = QMI_INDICATION,
		.msg_id = QMI_DFC_FLOW_STATUS_IND_V01,
		.ei = dfc_flow_status_ind_v01_ei,
		.decoded_size = sizeof(struct dfc_flow_status_ind_msg_v01),
		.fn = dfc_qmi_flow_status,
	},
	{
		.type = QMI_INDICATION,
		.msg_id = QMI_DFC_TX_LINK_STATUS_IND_V01,
		.ei = dfc_tx_link_status_ind_v01_ei,
		.decoded_size = sizeof(struct dfc_tx_link_status_ind_msg_v01),
		.fn = dfc_qmi_tx_status,
	},
	{}
};

struct rmnet_dfc_client *
rmnet_dfc_qmi_start(struct rmnet_port *port, u32 instance, u32 ep_type, u32 iface)
{
	struct rmnet_dfc_client *client;
	int ret;

	client = kzalloc_obj(*client);
	if (!client)
		return ERR_PTR(-ENOMEM);

	client->port = port;
	client->ep_type = ep_type;
	client->iface = iface;
	spin_lock_init(&client->lock);
	INIT_WORK(&client->bind_work, dfc_qmi_bind_work);
	INIT_WORK(&client->query_work, dfc_qmi_query_work);

	ret = qmi_handle_init(&client->qmi, DFC_QMI_RX_LEN, &dfc_qmi_ops, dfc_qmi_handlers);
	if (ret < 0)
		goto free_client;

	ret = qmi_add_lookup(&client->qmi, DFC_SERVICE_ID_V01, DFC_SERVICE_VERS_V01, instance);
	if (ret < 0) {
		rmnet_dfc_qmi_stop(client);
		return ERR_PTR(ret);
	}

	return client;

free_client:
	kfree(client);
	return ERR_PTR(ret);
}

void rmnet_dfc_qmi_stop(struct rmnet_dfc_client *client)
{
	scoped_guard(spinlock_bh, &client->lock) {
		client->stopping = true;
		dfc_qmi_disconnect(client);
	}
	cancel_work_sync(&client->bind_work);
	cancel_work_sync(&client->query_work);
	qmi_handle_release(&client->qmi);
	kfree(client);
}
