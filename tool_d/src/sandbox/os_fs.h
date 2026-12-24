/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/* @file os_fs.h */

#ifndef AIRY_RT_TOOL_OS_FS_H
#define AIRY_RT_TOOL_OS_FS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Canonicalize path into caller buffer; fails if result would not fit. */
int os_fs_realpath(const char *path, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_TOOL_OS_FS_H */
