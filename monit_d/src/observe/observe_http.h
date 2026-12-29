// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

#ifndef AIRY_RT_MONIT_D_OBSERVE_HTTP_H
#define AIRY_RT_MONIT_D_OBSERVE_HTTP_H

#include <stdint.h>

#define OBS_HTTP_PORT 9091
#define OBS_HTTP_BUF 65536

int obs_http_start(void);
void obs_http_stop(void);
int obs_rpc_ready(void);
uint64_t obs_rpc_uptime(void);
uint64_t obs_http_tick(void);

#endif
