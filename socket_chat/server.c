/* ============================================================================
 * socket_chat/server.c - Multithreaded TCP Chat Server
 *
 * PURPOSE:
 *   Listens for incoming client TCP connections, manages up to 10 active
 *   client slots, and broadcasts received chat lines to all other connected
 *   peers. Operates in console mode (no graphical dependencies).
 *
 * THREAD CONCURRENCY MODEL:
 *   - Acceptor Thread (Main): Runs in main(), bound to the listening socket,
 *     accepting new client connections in a loop and spawning worker threads.
 *   - Worker Threads: One detached thread per connected client running
 *     client_thread(). Reads newline-delimited lines and broadcasts them.
 *
 * RECOMMENDED READING ORDER:
 *   1. main()          - Socket creation, binding, listening, and accept loop.
 *   2. client_thread() - Per-client thread lifecycle, reading lines and cleanup.
 *   3. broadcast()     - Mutex-protected message dispatching to peer clients.
 * ============================================================================
 */

#include "net_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* Global client registry */
static int g_clients[MAX_CLIENTS];
static pthread_mutex_t g_clients_lock = PTHREAD_MUTEX_INITIALIZER;

/* Context passed to each client worker thread */
typedef struct {
    int slot;
    int fd;
    char ip[INET_ADDRSTRLEN];
    int port;
} ClientContext;

/* Broadcast a message to all connected clients except the sender */
static void broadcast(const char *msg, size_t len, int sender_fd)
{
    /* LEARN: critical section & concurrency tradeoff.
     * Several client threads share g_clients[]. Without this lock, one thread
     * could close a socket and free a slot while another thread is iterating
     * and writing to that descriptor, leading to race conditions or EBADF.
     *
     * TRADEOFF NOTE:
     * Sending under the lock ensures consistency, but means a single slow or
     * stalled network client can temporarily delay broadcasts to other clients.
     * In high-performance systems, non-blocking I/O with per-client send queues
     * is preferred, but for this small group chat, locking is simple and robust. */
    pthread_mutex_lock(&g_clients_lock);

    for (int i = 0; i < MAX_CLIENTS; i++) {
        int target_fd = g_clients[i];
        if (target_fd != -1 && target_fd != sender_fd) {
            ssize_t sent = send_all(target_fd, msg, len);
            if (sent < 0) {
                fprintf(stderr, "[Server] Error broadcasting to client at slot %d (fd %d)\n", i, target_fd);
            }
        }
    }

    pthread_mutex_unlock(&g_clients_lock);
}

/* Worker thread function handling a single connected client */
static void *client_thread(void *arg)
{
    ClientContext *ctx = (ClientContext *)arg;
    int slot = ctx->slot;
    int fd = ctx->fd;
    char client_ip[INET_ADDRSTRLEN];
    int client_port = ctx->port;
    snprintf(client_ip, sizeof(client_ip), "%s", ctx->ip);
    free(ctx);

    printf("[Server] Client joined: slot %d, IP %s:%d (socket %d)\n",
           slot, client_ip, client_port, fd);

    /* LEARN: TCP byte stream framing.
     * TCP provides an unstructured stream of bytes with no boundary guarantees.
     * A single message might arrive fragmented across multiple packets, or
     * multiple messages might be coalesced. Wrapping a duplicate file descriptor
     * with fdopen() allows using fgets() to efficiently buffer and extract
     * newline-terminated ("\n") protocol frames. */
    int read_fd = dup(fd);
    if (read_fd < 0) {
        perror("[Server] dup() failed for client socket");
        goto cleanup;
    }

    FILE *rx_stream = fdopen(read_fd, "r");
    if (!rx_stream) {
        perror("[Server] fdopen() failed");
        close(read_fd);
        goto cleanup;
    }

    char rx_buffer[MAX_LINE + 32];
    while (fgets(rx_buffer, sizeof(rx_buffer), rx_stream) != NULL) {
        /* Strip trailing newlines or carriage returns */
        size_t len = strlen(rx_buffer);
        while (len > 0 && (rx_buffer[len - 1] == '\n' || rx_buffer[len - 1] == '\r')) {
            rx_buffer[len - 1] = '\0';
            len--;
        }

        if (len == 0) {
            continue; /* Ignore blank lines */
        }

        /* Sanitize string length to prevent overflow in outbound buffer */
        if (len > MAX_LINE) {
            rx_buffer[MAX_LINE] = '\0';
            len = MAX_LINE;
        }

        printf("[Server] [Slot %d] %s\n", slot, rx_buffer);

        /* Format frame with newline for forwarding to peers */
        char out_frame[MAX_LINE + 4];
        int out_len = snprintf(out_frame, sizeof(out_frame), "%s\n", rx_buffer);
        if (out_len > 0) {
            broadcast(out_frame, (size_t)out_len, fd);
        }
    }

    /* fgets returned NULL -> client disconnected or connection encountered an error */
    fclose(rx_stream);

cleanup:
    /* LEARN: critical section for slot cleanup.
     * Must acquire g_clients_lock before modifying the shared client table. */
    pthread_mutex_lock(&g_clients_lock);
    g_clients[slot] = -1;
    pthread_mutex_unlock(&g_clients_lock);

    close(fd);
    printf("[Server] Client left: slot %d, IP %s:%d\n", slot, client_ip, client_port);
    return NULL;
}

int main(int argc, char *argv[])
{
    int port = DEFAULT_PORT;
    if (argc >= 2) {
        port = atoi(argv[1]);
        if (port <= 0 || port > 65535) {
            fprintf(stderr, "Invalid port number. Usage: %s [port]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    /* Initialize client slot table */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        g_clients[i] = -1;
    }

    /* LEARN: socket creation.
     * socket() asks the OS kernel to allocate an endpoint for IPv4 (AF_INET)
     * stream communication using TCP (SOCK_STREAM). */
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("[Server] socket() creation failed");
        return EXIT_FAILURE;
    }

    /* Allow rapid server restarts without getting blocked by TIME_WAIT state */
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("[Server] setsockopt(SO_REUSEADDR) failed");
        close(server_fd);
        return EXIT_FAILURE;
    }

    /* LEARN: bind() system call.
     * Associates the socket with a local IPv4 interface (INADDR_ANY binds to
     * all available network interfaces) and the requested port number. */
    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htons((uint16_t)port);

    if (bind(server_fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        perror("[Server] bind() failed");
        close(server_fd);
        return EXIT_FAILURE;
    }

    /* LEARN: listen() system call.
     * Places the socket into passive listening mode, marking it ready to accept
     * incoming connection requests with a connection backlog limit. */
    if (listen(server_fd, MAX_CLIENTS) < 0) {
        perror("[Server] listen() failed");
        close(server_fd);
        return EXIT_FAILURE;
    }

    printf("[Server] Listening on 0.0.0.0:%d (Max %d clients)...\n", port, MAX_CLIENTS);

    /* Main connection acceptance loop */
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        /* LEARN: blocking call.
         * accept() blocks the main thread until a new TCP handshake completes.
         * It returns a brand-new connected socket descriptor for this client. */
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue; /* Interrupted by signal, retry */
            }
            perror("[Server] accept() failed");
            break;
        }

        /* Check for an available slot in the client array under lock */
        pthread_mutex_lock(&g_clients_lock);
        int free_slot = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (g_clients[i] == -1) {
                free_slot = i;
                g_clients[i] = client_fd;
                break;
            }
        }
        pthread_mutex_unlock(&g_clients_lock);

        if (free_slot == -1) {
            fprintf(stderr, "[Server] Connection rejected: server is full (max %d clients).\n", MAX_CLIENTS);
            const char *full_msg = "[Server] Room is full. Disconnecting.\n";
            send_all(client_fd, full_msg, strlen(full_msg));
            close(client_fd);
            continue;
        }

        /* Prepare heap-allocated context to pass safely to the detached thread */
        ClientContext *ctx = (ClientContext *)malloc(sizeof(ClientContext));
        if (!ctx) {
            perror("[Server] malloc failed for client context");
            pthread_mutex_lock(&g_clients_lock);
            g_clients[free_slot] = -1;
            pthread_mutex_unlock(&g_clients_lock);
            close(client_fd);
            continue;
        }

        ctx->slot = free_slot;
        ctx->fd = client_fd;
        inet_ntop(AF_INET, &client_addr.sin_addr, ctx->ip, sizeof(ctx->ip));
        ctx->port = ntohs(client_addr.sin_port);

        /* LEARN: pthread_create & thread detachment.
         * Spawns a dedicated worker thread for the client. Passing a heap pointer
         * avoids race conditions that would occur if passing the address of a local
         * loop variable. We detach the thread so its resources are automatically
         * reclaimed upon exit without requiring the main thread to call pthread_join(). */
        pthread_t tid;
        int rc = pthread_create(&tid, NULL, client_thread, ctx);
        if (rc != 0) {
            fprintf(stderr, "[Server] pthread_create failed: %d\n", rc);
            pthread_mutex_lock(&g_clients_lock);
            g_clients[free_slot] = -1;
            pthread_mutex_unlock(&g_clients_lock);
            close(client_fd);
            free(ctx);
            continue;
        }

        pthread_detach(tid);
    }

    close(server_fd);
    return EXIT_SUCCESS;
}
