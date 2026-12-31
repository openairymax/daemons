// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file channel_service.c
 * @brief Channel 服务 POSIX 策略注入：三后端钩子与 SOCKET/SHM/PIPE 打开域。
 *
 * 生命周期/close/查询簿记已下沉 channel_book.c 双平台单源；本文件是
 * POSIX 策略面：
 *   - backend_svc_init/start  socket_dir 逐级 mkdir 自举与补创
 *   - backend_entry_free      socket/shm 平台资源回收
 *   - channel_service_open    三传输建立（AF_UNIX SOCKET / shm_open SHM /
 *                             mkfifo PIPE）
 * 收发与连通性探测见 channel_io.c；Windows 策略见 channel_win32.c。
 */

#include "airy_mman.h"
#include "daemon_errors.h"
#include "daemon_platform_ext.h"
#include "airy_memory.h"
#include "channel_service_internal.h"
#include "io.h"
#include "string_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "error.h"

int backend_svc_init(channel_service_t *svc)
{
    /* 自举 socket_dir（SOCKET/PIPE 通道端点目录）：新系统上默认目录
     * /var/tmp/agentrt/channels 不存在，create_socket_channel() 的 bind()
     * 会因 ENOENT 失败（channel.* 返回 -32603）。目录自举统一走基础库
     * 幂等实现，不依赖外部预创建。 */
    const char *dir = svc->config.socket_dir;
    if (!dir[0]) {
        fprintf(stderr, "channel: empty socket_dir\n");
        return -1;
    }
    if (airy_io_mkdir_p(dir, 0755) != 0) {
        fprintf(stderr, "channel: mkdir %s failed\n", dir);
        return -1;
    }
    return 0;
}

int backend_svc_start(channel_service_t *svc)
{
    /* O-44：启动前补创目录失败必须上抛，调用方据此保持 running/healthy
     * 为假；吞掉返回值会让簿记层把「目录不可写」记成「服务已就绪」。 */
    if (svc->config.socket_dir[0] && airy_io_mkdir_p(svc->config.socket_dir, 0755) != 0) {
        fprintf(stderr, "channel: mkdir %s failed on start\n", svc->config.socket_dir);
        return -1;
    }
    return 0;
}

void backend_entry_free(channel_entry_t *entry)
{
    if (entry->socket_fd >= 0) {
        close(entry->socket_fd);
        if (entry->info.type == CHANNEL_TYPE_SOCKET && entry->info.endpoint[0]) {
            /* 0.1.21 手册 D：只删自己绑定的节点，避免误删接管者的 endpoint。 */
            if (!entry->ep_ident ||
                airy_sock_path_owned(entry->info.endpoint, entry->ep_dev, entry->ep_ino))
                unlink(entry->info.endpoint);
            entry->ep_ident = 0;
        }
        entry->socket_fd = -1;
    }

    if (entry->shm_ptr && entry->shm_ptr != MAP_FAILED) {
        munmap(entry->shm_ptr, entry->shm_size);
        entry->shm_ptr = NULL;
    }
    if (entry->shm_fd >= 0) {
        close(entry->shm_fd);
        entry->shm_fd = -1;
    }
    if (entry->shm_name[0]) {
        shm_unlink(entry->shm_name);
        entry->shm_name[0] = '\0';
    }
}

static int create_socket_channel(channel_entry_t *entry, const char *endpoint, int backlog)
{
    /* 清理陈旧节点 → bind → listen 收敛在 commons/platform。 */
    int fd = (int)airy_sock_bind_unix(endpoint, backlog, 0);
    if (fd < 0) {
        if (errno == ENAMETOOLONG) {
            AIRY_ERROR(AIRY_ERR_INVALID_PARAM, "channel endpoint too long");
            return AIRY_ERR_INVALID_PARAM;
        }
        AIRY_ERROR(AIRY_ERR_IO, "bind/listen failed on endpoint");
        return AIRY_ERR_IO;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    entry->socket_fd = fd;
    entry->ep_ident =
        airy_sock_path_ident(endpoint, &entry->ep_dev, &entry->ep_ino) == 0;
    return 0;
}

static int create_shm_channel(channel_entry_t *entry, const char *endpoint)
{

    char channel_id_copy[sizeof(entry->shm_name)];
    snprintf(channel_id_copy, sizeof(channel_id_copy), "%s", entry->info.channel_id);
    snprintf(entry->shm_name, sizeof(entry->shm_name), "%s%s", "/airy_ch_", channel_id_copy);

    size_t shm_size = entry->info.buffer_size > 0 ? entry->info.buffer_size : 65536;

    int fd = shm_open(entry->shm_name, O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        AIRY_ERROR(AIRY_ERR_IO, "shm_open failed");
        return AIRY_ERR_IO;
    }

    if (ftruncate(fd, (off_t)shm_size) < 0) {
        close(fd);
        shm_unlink(entry->shm_name);
        AIRY_ERROR(AIRY_ERR_IO, "ftruncate failed on shm");
        return AIRY_ERR_IO;
    }

    void *ptr = mmap(NULL, shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        shm_unlink(entry->shm_name);
        AIRY_ERROR(AIRY_ERR_IO, "mmap failed on shm");
        return AIRY_ERR_IO;
    }

    __builtin_memset(ptr, 0, shm_size);

    entry->shm_fd = fd;
    entry->shm_ptr = ptr;
    entry->shm_size = shm_size;
    return 0;
}

int channel_service_open(channel_service_t *svc, const char *channel_id, const char *name,
                         channel_type_t type, const char *endpoint)
{
    if (!svc || !channel_id || !name)
        return AIRY_ERR_INVALID_PARAM;
    if (svc->channel_count >= svc->config.max_channels) {
        AIRY_ERROR(AIRY_ERR_OVERFLOW, "channel count limit reached");
        return AIRY_ERR_OVERFLOW;
    }

    airy_mtx_lock(&svc->lock);
    if (find_channel(svc, channel_id)) {
        airy_mtx_unlock(&svc->lock);
        AIRY_ERROR(AIRY_ERR_UNKNOWN, "channel already exists");
        return AIRY_ERR_UNKNOWN;
    }

    channel_entry_t *entry = &svc->channels[svc->channel_count];
    __builtin_memset(entry, 0, sizeof(channel_entry_t));
    entry->socket_fd = -1;
    entry->shm_fd = -1;

    AIRY_STRNCPY_TERM(entry->info.channel_id, channel_id, sizeof(entry->info.channel_id));
    AIRY_STRNCPY_TERM(entry->info.name, name, sizeof(entry->info.name));
    entry->info.type = type;
    entry->info.status = CHANNEL_STATUS_OPEN;
    entry->info.buffer_size = svc->config.default_buffer_size;

    if (endpoint) {
        AIRY_STRNCPY_TERM(entry->info.endpoint, endpoint, sizeof(entry->info.endpoint));
    } else {
        if (type == CHANNEL_TYPE_SOCKET) {
            snprintf(entry->info.endpoint, sizeof(entry->info.endpoint), "%s/%s.sock",
                     svc->config.socket_dir, channel_id);
        } else if (type == CHANNEL_TYPE_SHM) {
            snprintf(entry->info.endpoint, sizeof(entry->info.endpoint), "%s%s",
                     svc->config.shm_prefix, channel_id);
        }
    }

    entry->info.created_at = airy_time_ms();
    entry->info.last_activity = entry->info.created_at;

    int rc = 0;
    switch (type) {
    case CHANNEL_TYPE_SOCKET:
        rc = create_socket_channel(entry, entry->info.endpoint, (int)svc->config.socket_backlog);
        break;
    case CHANNEL_TYPE_SHM:
        rc = create_shm_channel(entry, entry->info.endpoint);
        break;
    case CHANNEL_TYPE_PIPE:
        if (entry->info.endpoint[0]) {
            rc = mkfifo(entry->info.endpoint, 0666);
            if (rc < 0 && errno != EEXIST)
                rc = AIRY_ERR_IO;
            else
                rc = 0;
        }
        break;
    default:
        rc = AIRY_ERR_NOT_SUPPORTED;
        break;
    }

    if (rc < 0) {
        airy_mtx_unlock(&svc->lock);
        AIRY_ERROR(AIRY_ERR_IO, "channel creation failed");
        return AIRY_ERR_IO;
    }

    entry->recv_buffer_size = entry->info.buffer_size;
    entry->recv_buffer = (uint8_t *)AIRY_CALLOC(1, entry->recv_buffer_size);
    if (!entry->recv_buffer) {
        channel_entry_free(entry);
        airy_mtx_unlock(&svc->lock);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    svc->channel_count++;
    airy_mtx_unlock(&svc->lock);
    return 0;
}
