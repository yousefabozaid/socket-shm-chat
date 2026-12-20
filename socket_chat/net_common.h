/* ============================================================================
 * socket_chat/net_common.h - Shared Networking Definitions and Helpers
 *
 * PURPOSE:
 *   Contains constants and networking primitives shared between the TCP server
 *   and TCP client, specifically message buffer limits, default port, and
 *   the send_all() utility function.
 * ============================================================================
 */

#ifndef NET_COMMON_H
#define NET_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define DEFAULT_PORT    5000
#define MAX_CLIENTS     10
#define MAX_NAME        24    /* includes the '\0' */
#define MAX_TEXT        201   /* 200 characters + '\0' */
#define MAX_LINE        256   /* "name: text" */

/* LEARN: TCP byte stream & partial sends.
 * In stream-oriented sockets (SOCK_STREAM), send() may transmit fewer bytes
 * than requested depending on network buffers and congestion windows.
 * send_all() loops until all bytes in the buffer are transmitted or a fatal
 * error occurs. We specify MSG_NOSIGNAL to prevent the OS from generating
 * SIGPIPE if the remote peer closed the connection prematurely; instead,
 * send() fails with EPIPE. */
static inline ssize_t send_all(int fd, const void *buf, size_t len)
{
    const char *ptr = (const char *)buf;
    size_t total_sent = 0;

    while (total_sent < len) {
        ssize_t bytes = send(fd, ptr + total_sent, len - total_sent, MSG_NOSIGNAL);
        if (bytes < 0) {
            if (errno == EINTR) {
                /* System call was interrupted by a signal, retry */
                continue;
            }
            return -1; /* Transmission failure */
        }
        if (bytes == 0) {
            /* Peer closed connection unexpectedly */
            break;
        }
        total_sent += (size_t)bytes;
    }

    return (ssize_t)total_sent;
}

#endif /* NET_COMMON_H */
