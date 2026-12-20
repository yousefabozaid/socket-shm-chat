/* ============================================================================
 * shm_chat/shm_chat.c - Serverless Shared-Memory Chat Application
 *
 * PURPOSE:
 *   Entry point for the serverless group chat system. Multiple processes on the
 *   same host coordinate through POSIX shared memory and named semaphores.
 *   Provides the same immediate-mode GUI interface as the socket client.
 *
 * THREAD CONCURRENCY MODEL:
 *   - Main Thread: Owns the Raylib/Raygui UI event loop inside chat_ui_run()
 *     and dispatches user messages via on_send().
 *   - Receiver Thread: Blocks on the user slot's notification semaphore in
 *     receiver_thread(), waking up on new peer messages and updating ChatLog.
 *
 * RECOMMENDED READING ORDER:
 *   1. main()            - Flag parsing (--reset or user join), initialization.
 *   2. on_send()         - UI callback to write to the shared ring buffer.
 *   3. receiver_thread() - Semaphore wake loop and unread message collection.
 * ============================================================================
 */

#include "shm_ipc.h"
#include "chat_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>

/* Application state bundle */
typedef struct {
    ShmContext ipc;
    char name[MAX_NAME];
    ChatLog *log;
    atomic_int running;
} ShmApp;

/* Background receiver thread function */
static void *receiver_thread(void *arg)
{
    ShmApp *app = (ShmApp *)arg;

    /* Buffer to collect batches of new messages */
    Message batch[RING_SIZE];

    /* LEARN: semaphore event loop vs busy-waiting.
     * The thread sleeps inside shm_ipc_wait_notify() until another process
     * signals its notification semaphore (or main thread signals it to stop).
     * This achieves zero CPU utilization while idle. */
    while (atomic_load(&app->running)) {
        int res = shm_ipc_wait_notify(&app->ipc);
        if (res != 0) {
            /* System error or interrupt */
            continue;
        }

        /* Check if main thread signaled shutdown */
        if (!atomic_load(&app->running)) {
            break;
        }

        /* Retrieve all unread messages published by peers */
        int count = shm_ipc_collect_new(&app->ipc, batch, RING_SIZE);
        for (int i = 0; i < count; i++) {
            chatlog_add(app->log, batch[i].line);
        }
    }

    return NULL;
}

/* Callback invoked when the user submits a message from the GUI */
static void on_send(const char *text, void *user_data)
{
    ShmApp *app = (ShmApp *)user_data;
    if (!text || strlen(text) == 0) return;

    /* Format line: "name: text" */
    char full_line[MAX_LINE];
    snprintf(full_line, sizeof(full_line), "%s: %s", app->name, text);

    /* LEARN: immediate local echo & broadcast.
     * We add to our local GUI chat log immediately.
     * Peer processes will see the message in the shared ring and add it
     * via their receiver thread. */
    chatlog_add(app->log, full_line);

    /* Write to the shared memory ring buffer and notify peers */
    if (shm_ipc_send(&app->ipc, full_line) != 0) {
        chatlog_add(app->log, "* error: failed to write message to shared memory");
    }
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <name>           (Join group chat)\n", argv[0]);
        fprintf(stderr, "       %s --reset          (Unlink shared memory & semaphores)\n", argv[0]);
        return EXIT_FAILURE;
    }

    /* Support recovery flag to unlink stale IPC objects */
    if (strcmp(argv[1], "--reset") == 0) {
        shm_ipc_reset();
        return EXIT_SUCCESS;
    }

    const char *user_name = argv[1];
    size_t name_len = strlen(user_name);
    if (name_len == 0 || name_len >= MAX_NAME) {
        fprintf(stderr, "Error: Name must be between 1 and %d characters.\n", MAX_NAME - 1);
        return EXIT_FAILURE;
    }

    ShmApp app;
    memset(&app, 0, sizeof(app));
    snprintf(app.name, sizeof(app.name), "%s", user_name);
    atomic_init(&app.running, 1);

    printf("Attempting to join shared memory chat room as '%s'...\n", user_name);

    /* Join the shared memory chat room */
    int join_res = shm_ipc_join(&app.ipc);
    if (join_res == -2) {
        fprintf(stderr, "Error: Chat room is full! Maximum %d active users allowed.\n", MAX_USERS);
        return EXIT_FAILURE;
    } else if (join_res != 0) {
        fprintf(stderr, "Error: Failed to join shared memory room. Run '%s --reset' if previous session crashed.\n", argv[0]);
        return EXIT_FAILURE;
    }

    printf("Joined successfully at slot %d (PID %d).\n", app.ipc.my_slot, (int)getpid());

    /* Initialize GUI chat log */
    ChatLog chat_log;
    chatlog_init(&chat_log);
    app.log = &chat_log;

    char banner[MAX_LINE];
    snprintf(banner, sizeof(banner), "* Joined shared memory chat as '%s' (Slot %d)", user_name, app.ipc.my_slot);
    chatlog_add(&chat_log, banner);

    /* Start the background receiver thread */
    pthread_t rx_tid;
    int rc = pthread_create(&rx_tid, NULL, receiver_thread, &app);
    if (rc != 0) {
        fprintf(stderr, "Failed to create receiver thread: %d\n", rc);
        shm_ipc_leave(&app.ipc);
        chatlog_destroy(&chat_log);
        return EXIT_FAILURE;
    }

    /* Set up window title */
    char window_title[128];
    snprintf(window_title, sizeof(window_title), "Shared-Memory Chat - %s [Slot %d]", user_name, app.ipc.my_slot);

    /* Run Raylib/Raygui UI on the main thread */
    chat_ui_run(window_title, &chat_log, on_send, &app);

    /* LEARN: thread shutdown & self-wakeup.
     * Setting running = 0 tells receiver_thread() to terminate.
     * We post to our own notification semaphore to immediately unblock
     * the receiver thread if it is currently waiting in sem_wait().
     * We then join the thread and leave the shared memory room. */
    atomic_store(&app.running, 0);
    shm_ipc_post_notify(&app.ipc, app.ipc.my_slot);

    pthread_join(rx_tid, NULL);

    /* Relinquish claimed slot and close local IPC handles */
    shm_ipc_leave(&app.ipc);
    chatlog_destroy(&chat_log);

    printf("Exited shared memory chat cleanly.\n");
    return EXIT_SUCCESS;
}
