/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RMNET_GENL_H_
#define _RMNET_GENL_H_

int rmnet_core_genl_init(void);
void rmnet_core_genl_exit(void);
void rmnet_core_account_tx(unsigned int len);

#endif
