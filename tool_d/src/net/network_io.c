// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file network_io.c
 * @brief Network module - send/receive IO and timeout domain.
 *
 * 从 network_common.c 拆出的数据面：发送/接收、整包收发与超时设置。
 * 连接生命周期、套接字辅助与统计/回调入口保留在核心域，跨文件声明
 * 见 network_common_internal.h，公共 API 与 ABI 不变。
 */

#include "network_common_internal.h"

airy_err_t network_send(network_connection_t *connection, const void *data, size_t length,
                        size_t *sent)
{
    if (!connection || !data || length == 0) {
        return AIRY_EINVAL;
    }

    if (connection->status != NETWORK_STATUS_CONNECTED) {
        snprintf(connection->error_msg, sizeof(connection->error_msg), "Not connected");
        return AIRY_ENOTCONN;
    }

#ifdef _WIN32
    int result = send(connection->sock, (const char *)data, (int)length, 0);
    if (result == SOCKET_ERROR) {
        int err = WSAGetLastError();
        snprintf(connection->error_msg, sizeof(connection->error_msg), "send() failed: %d", err);
        connection->stats.error_count++;
        return AIRY_EIO;
    }
#else
    ssize_t result = write(connection->fd, data, length);
    if (result < 0) {
        snprintf(connection->error_msg, sizeof(connection->error_msg), "write() failed: %s",
                 strerror(errno));
        connection->stats.error_count++;
        return AIRY_EIO;
    }
#endif

    if (sent) {
        *sent = (size_t)result;
    }

    connection->stats.bytes_sent += result;
    connection->stats.packets_sent++;

    if (connection->event_cb && result > 0) {
        connection->event_cb(connection, NETWORK_EVENT_DATA_SENT, data, result,
                             connection->event_user_data);
    }

    return AIRY_SUCCESS;
}

airy_err_t network_receive(network_connection_t *connection, void *buffer, size_t length,
                           size_t *received)
{
    if (!connection || !buffer || length == 0) {
        return AIRY_EINVAL;
    }

    if (connection->status != NETWORK_STATUS_CONNECTED) {
        return AIRY_ENOTCONN;
    }

#ifdef _WIN32
    int result = recv(connection->sock, (char *)buffer, (int)length, 0);
    if (result == SOCKET_ERROR) {
        int err = WSAGetLastError();
        snprintf(connection->error_msg, sizeof(connection->error_msg), "recv() failed: %d", err);
        connection->stats.error_count++;
        return AIRY_EIO;
    }
    if (result == 0) {
        snprintf(connection->error_msg, sizeof(connection->error_msg), "Connection closed");
        connection->status = NETWORK_STATUS_ERROR;
        return AIRY_ECONNRESET;
    }
#else
    ssize_t result = read(connection->fd, buffer, length);
    if (result < 0) {
        snprintf(connection->error_msg, sizeof(connection->error_msg), "read() failed: %s",
                 strerror(errno));
        connection->stats.error_count++;
        return AIRY_EIO;
    }
    if (result == 0) {
        snprintf(connection->error_msg, sizeof(connection->error_msg), "Connection closed");
        connection->status = NETWORK_STATUS_ERROR;
        return AIRY_ECONNRESET;
    }
#endif

    if (received) {
        *received = (size_t)result;
    }

    connection->stats.bytes_received += result;
    connection->stats.packets_received++;

    if (connection->event_cb && result > 0) {
        connection->event_cb(connection, NETWORK_EVENT_DATA_RECEIVED, buffer, result,
                             connection->event_user_data);
    }

    return AIRY_SUCCESS;
}

airy_err_t network_send_all(network_connection_t *connection, const void *data, size_t length)
{
    if (!connection || !data || length == 0) {
        return AIRY_EINVAL;
    }

    const uint8_t *ptr = (const uint8_t *)data;
    size_t remaining = length;
    int retries = 0;
    int max_retries = connection->config.max_retries > 0 ? connection->config.max_retries :
                                                           NETWORK_DEFAULT_MAX_RETRIES;

    while (remaining > 0) {
        size_t sent = 0;
        airy_err_t err = network_send(connection, ptr, remaining, &sent);
        if (err != AIRY_SUCCESS) {
            retries++;
            if (retries >= max_retries) {
                connection->stats.retry_count++;
                return err;
            }
            continue;
        }

        ptr += sent;
        remaining -= sent;
        retries = 0;
    }

    return AIRY_SUCCESS;
}

airy_err_t network_receive_exact(network_connection_t *connection, void *buffer, size_t length)
{
    if (!connection || !buffer || length == 0) {
        return AIRY_EINVAL;
    }

    uint8_t *ptr = (uint8_t *)buffer;
    size_t remaining = length;
    int retries = 0;
    int max_retries = connection->config.max_retries > 0 ? connection->config.max_retries :
                                                           NETWORK_DEFAULT_MAX_RETRIES;

    while (remaining > 0) {
        size_t received = 0;
        airy_err_t err = network_receive(connection, ptr, remaining, &received);
        if (err != AIRY_SUCCESS) {
            retries++;
            if (retries >= max_retries) {
                connection->stats.retry_count++;
                return err;
            }
            continue;
        }

        if (received == 0) {
            break;
        }

        ptr += received;
        remaining -= received;
        retries = 0;
    }

    if (remaining > 0) {
        return AIRY_ETIMEDOUT;
    }

    return AIRY_SUCCESS;
}

airy_err_t network_set_timeout(network_connection_t *connection, int timeout_ms)
{
    if (!connection) {
        return AIRY_EINVAL;
    }

    connection->config.timeout_ms = timeout_ms;

    if (connection->status == NETWORK_STATUS_CONNECTED) {
#ifdef _WIN32
        void *handle = (void *)(uintptr_t)connection->sock;
#else
        void *handle = (void *)(intptr_t)connection->fd;
#endif
        set_socket_timeout(handle, timeout_ms, 0);
        set_socket_timeout(handle, timeout_ms, 1);
    }

    return AIRY_SUCCESS;
}

airy_err_t network_set_rw_timeout(network_connection_t *connection, int read_timeout_ms,
                                  int write_timeout_ms)
{
    if (!connection) {
        return AIRY_EINVAL;
    }

    connection->config.read_timeout_ms = read_timeout_ms;
    connection->config.write_timeout_ms = write_timeout_ms;

    if (connection->status == NETWORK_STATUS_CONNECTED) {
#ifdef _WIN32
        void *handle = (void *)(uintptr_t)connection->sock;
#else
        void *handle = (void *)(intptr_t)connection->fd;
#endif
        set_socket_timeout(handle, read_timeout_ms, 1);
        set_socket_timeout(handle, write_timeout_ms, 0);
    }

    return AIRY_SUCCESS;
}
