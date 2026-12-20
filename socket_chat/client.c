/* ============================================================================
 * socket_chat/client.c - Graphical TCP Chat Client
 *
 * PURPOSE:
 *   Connects to the central TCP chat server, presents an immediate-mode GUI,
 *   dispatches user chat messages, and asynchronously renders incoming messages
 *   received from peer clients.
 *
 * THREAD CONCURRENCY MODEL:
 *   - Main Thread: Initializes sockets and the ChatLog, spawns the receiver
 *     thread, and executes the Raylib/Raygui UI loop via chat_ui_run().
 *   - Receiver Thread: Runs receiver_thread(), performing blocking reads on the
 *     TCP socket and adding incoming lines to the shared ChatLog.
 *
 * RECOMMENDED READING ORDER:
 *   1. main()            - Argument validation, socket connection, and lifecycle.
 *   2. on_send()         - Callback triggered by the GUI to transmit messages.
 *   3. receiver_thread() - Background thread reading from the network stream.
 * ============================================================================
 */

#include "net_common.h"
#include "chat_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* Application context shared between UI and network callbacks */
typedef struct {
    int socket_fd;
    char name[MAX_NAME];
    ChatLog *log;
} ClientContext;

/* Background worker thread that reads lines from the server */
static void *receiver_thread(void *arg)
{
    ClientContext *ctx = (ClientContext *)arg;

    /* Duplicate socket descriptor to bind with stdio buffered stream */
    int read_fd = dup(ctx->socket_fd);
    if (read_fd < 0) {
        perror("[Client] dup() failed for receiver socket");
        chatlog_add(ctx->log, "* failed to initialize receiver stream");
        return NULL;
    }

    FILE *rx_stream = fdopen(read_fd, "r");
    if (!rx_stream) {
        perror("[Client] fdopen() failed");
        close(read_fd);
        chatlog_add(ctx->log, "* failed to open receiver stream");
        return NULL;
    }

    char rx_buffer[MAX_LINE + 32];

    /* LEARN: blocking I/O on background thread.
     * fgets() blocks until a newline delimiter is received or the socket is closed.
     * Running this on a background thread allows the main GUI thread to maintain
     * a responsive 60 FPS frame rate without stutter. */
    while (fgets(rx_buffer, sizeof(rx_buffer), rx_stream) != NULL) {
        size_t len = strlen(rx_buffer);
        while (len > 0 && (rx_buffer[len - 1] == '\n' || rx_buffer[len - 1] == '\r')) {
            rx_buffer[len - 1] = '\0';
            len--;
        }

        if (len == 0) continue;

        /* Append to shared chat log; chatlog_add is thread-safe */
        chatlog_add(ctx->log, rx_buffer);
    }

    /* Connection closed or shutdown signaled */
    chatlog_add(ctx->log, "* disconnected from server");
    fclose(rx_stream);
    return NULL;
}

/* Callback invoked by the GUI when the user presses Enter or clicks Send */
static void on_send(const char *text, void *user_data)
{
    ClientContext *ctx = (ClientContext *)user_data;
    if (!text || strlen(text) == 0) return;

    /* Build message line: "name: text" */
    char full_line[MAX_LINE];
    snprintf(full_line, sizeof(full_line), "%s: %s", ctx->name, text);

    /* Format wire frame with trailing newline */
    char wire_frame[MAX_LINE + 4];
    int frame_len = snprintf(wire_frame, sizeof(wire_frame), "%s\n", full_line);

    /* LEARN: optimistic local echo vs server broadcast.
     * We add the message to our local chat log immediately for instant visual
     * feedback. The server's broadcast logic skips forwarding back to the sender. */
    chatlog_add(ctx->log, full_line);

    /* Transmit to server */
    ssize_t sent = send_all(ctx->socket_fd, wire_frame, (size_t)frame_len);
    if (sent < 0) {
        chatlog_add(ctx->log, "* error: failed to send message to server");
    }
}

int main(int argc, char *argv[])
{
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "Usage: %s <server_ip> <name> [port]\n", argv[0]);
        fprintf(stderr, "Example: %s 127.0.0.1 Alice 5000\n", argv[0]);
        return EXIT_FAILURE;
    }

    const char *server_ip = argv[1];
    const char *user_name = argv[2];
    int port = DEFAULT_PORT;

    if (argc == 4) {
        port = atoi(argv[3]);
        if (port <= 0 || port > 65535) {
            fprintf(stderr, "Error: Invalid port number '%s'.\n", argv[3]);
            return EXIT_FAILURE;
        }
    }

    /* Validate user name length (1 to MAX_NAME - 1 characters) */
    size_t name_len = strlen(user_name);
    if (name_len == 0 || name_len >= MAX_NAME) {
        fprintf(stderr, "Error: Name must be between 1 and %d characters.\n", MAX_NAME - 1);
        return EXIT_FAILURE;
    }

    /* LEARN: socket creation and IPv4 address parsing.
     * inet_pton converts the presentation string (e.g. "192.168.1.10") into
     * binary network byte order format. */
    int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_fd < 0) {
        perror("Error creating socket");
        return EXIT_FAILURE;
    }

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons((uint16_t)port);

    if (inet_pton(AF_INET, server_ip, &serv_addr.sin_addr) <= 0) {
        fprintf(stderr, "Error: Invalid or unsupported IP address '%s'.\n", server_ip);
        close(sock_fd);
        return EXIT_FAILURE;
    }

    /* LEARN: connect() system call.
     * Initiates the three-way TCP handshake with the server. If the server is
     * offline or port blocked, connect() returns -1 with errno set. */
    printf("Connecting to %s:%d as '%s'...\n", server_ip, port, user_name);
    if (connect(sock_fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        perror("Connection to server failed");
        close(sock_fd);
        return EXIT_FAILURE;
    }

    printf("Connected successfully.\n");

    /* Initialize GUI chat log */
    ChatLog chat_log;
    chatlog_init(&chat_log);

    char welcome_msg[MAX_LINE];
    snprintf(welcome_msg, sizeof(welcome_msg), "* Connected to %s:%d as %s", server_ip, port, user_name);
    chatlog_add(&chat_log, welcome_msg);

    ClientContext ctx;
    ctx.socket_fd = sock_fd;
    snprintf(ctx.name, sizeof(ctx.name), "%s", user_name);
    ctx.log = &chat_log;

    /* Start the background receiver thread */
    pthread_t rx_thread;
    int rc = pthread_create(&rx_thread, NULL, receiver_thread, &ctx);
    if (rc != 0) {
        fprintf(stderr, "Failed to create receiver thread: %d\n", rc);
        close(sock_fd);
        chatlog_destroy(&chat_log);
        return EXIT_FAILURE;
    }

    /* Build window title */
    char window_title[128];
    snprintf(window_title, sizeof(window_title), "Socket Chat - %s (%s:%d)", user_name, server_ip, port);

    /* Run Raylib/Raygui UI on the main thread */
    chat_ui_run(window_title, &chat_log, on_send, &ctx);

    /* LEARN: clean socket shutdown & thread synchronization.
     * Calling shutdown(..., SHUT_RDWR) immediately interrupts blocking reads
     * on the background receiver thread by forcing EOF on the socket stream.
     * We then call pthread_join() to ensure the thread has cleanly exited
     * before freeing stack/heap resources. */
    shutdown(sock_fd, SHUT_RDWR);
    pthread_join(rx_thread, NULL);
    close(sock_fd);

    /* Destroy chat log resources */
    chatlog_destroy(&chat_log);
    printf("Exited cleanly.\n");
    return EXIT_SUCCESS;
}
