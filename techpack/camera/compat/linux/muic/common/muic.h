/* SPDX-License-Identifier: GPL-2.0-only */
/* Minimal compat header for cam_sensor_core.c (A73 S2MU106 flash AFC voltage control) */
#ifndef __CAM_COMPAT_MUIC_H__
#define __CAM_COMPAT_MUIC_H__

#define SIOP (1 << 0)
#define AFC_REQUEST_CHARGER SIOP
#define FLED (1 << 1)
#define AFC_REQUEST_MST (1 << 2)
#define AFC_REQUEST_MFC (1 << 3)

extern int muic_afc_request_voltage(int cause, int voltage);

#endif /* __CAM_COMPAT_MUIC_H__ */
