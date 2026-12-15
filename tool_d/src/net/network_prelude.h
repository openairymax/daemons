// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file network_prelude.h
 * @brief Network family platform prelude: shared socket/system headers,
 *        strdup mapping and the Winsock init contract.
 *
 * 只消费平台底屏的单元（如 builtin_net_guard.c 的地址解析）引本窄头，
 * 不引 network_common_internal.h，避免把内部连接结构面的扇入推过 G13
 * 红线（load ≤ 5）。
 */

#ifndef AIRY_NETWORK_PRELUDE_H
#define AIRY_NETWORK_PRELUDE_H

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define _CRT_NONSTDC_NO_DEPRECATE
#ifdef _WIN32
#define strdup _strdup
#endif
#include <stdarg.h>
#include "atomic_compat.h"

#include "error.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

int network_init_winsock(void);

#endif /* AIRY_NETWORK_PRELUDE_H */
