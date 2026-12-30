/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2019-2020, The Linux Foundation. All rights reserved. */
#ifndef _RMNET_QMI_H
#define _RMNET_QMI_H

#include <linux/soc/qcom/qmi.h>

enum data_ep_type_enum_v01 {
	DATA_EP_TYPE_ENUM_MIN_ENUM_VAL_V01 = INT_MIN,
	DATA_EP_TYPE_RESERVED_V01 = 0x00,
	DATA_EP_TYPE_HSIC_V01 = 0x01,
	DATA_EP_TYPE_HSUSB_V01 = 0x02,
	DATA_EP_TYPE_PCIE_V01 = 0x03,
	DATA_EP_TYPE_EMBEDDED_V01 = 0x04,
	DATA_EP_TYPE_ENUM_MAX_ENUM_VAL_V01 = INT_MAX
};

struct data_ep_id_type_v01 {
	enum data_ep_type_enum_v01 ep_type;
	u32 iface_id;
};

extern const struct qmi_elem_info data_ep_id_type_v01_ei[];

int rmnet_qmi_request(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
		      unsigned int id, size_t len, const struct qmi_elem_info *req_ei,
		      const void *req, const struct qmi_elem_info *resp_ei,
		      struct qmi_response_type_v01 *resp);

#endif
