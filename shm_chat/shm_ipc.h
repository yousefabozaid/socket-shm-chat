/* ============================================================================
 * shm_chat/shm_ipc.h - Shared Memory & Semaphore IPC Interface
 *
 * PURPOSE:
 *   Declares the data structures, semaphore names, and IPC lifecycle operations
 *   for serverless group chat using POSIX shared memory (shm_open, mmap)
 *   and POSIX named semaphores (sem_open).
 * ============================================================================
 */

#ifndef SHM_IPC_H
#define SHM_IPC_H

#include <sys/types.h>
#include <semaphore.h>
#include <stdbool.h>
#include "chat_ui.h"

#define MAX_USERS       10
#define RING_SIZE       100
#define SHM_MAGIC       0x4F534348U /* 'OSCH' */
#define SHM_NAME        "/oschat_shm"
#define SEM_LOCK_NAME   "/oschat_lock"
#define SEM_NOTIFY_BASE "/oschat_notify_"

typedef struct {
    char line[MAX_LINE];
    int sender; /* slot index of sender */
} Message;

typedef struct {
    unsigned int  magic;             /* shows the memory is initialized */
    unsigned long next_seq;          /* total messages ever written */
    pid_t         users[MAX_USERS];  /* 0 = free slot, else PID of active user */
    Message       ring[RING_SIZE];   /* message n is at n % RING_SIZE */
} SharedChat;

/* Global or instance IPC context */
typedef struct {
    int shm_fd;
    SharedChat *shm_ptr;
    sem_t *lock_sem;
    sem_t *notify_sems[MAX_USERS];
    int my_slot;
    unsigned long my_next;
} ShmContext;

/* Unlinks all POSIX shared memory and semaphores */
int shm_ipc_reset(void);

/* Initializes and joins the shared memory chat.
 * Returns 0 on success, -1 on fatal error, -2 if room is full. */
int shm_ipc_join(ShmContext *ctx);

/* Writes a message to the ring buffer and signals all other active peers */
int shm_ipc_send(ShmContext *ctx, const char *line);

/* Waits on slot's notification semaphore (interrupt-safe) */
int shm_ipc_wait_notify(ShmContext *ctx);

/* Posts to slot's notification semaphore (used to wake receiver on exit) */
void shm_ipc_post_notify(ShmContext *ctx, int slot);

/* Fetches newly posted messages from peers since *io_my_next.
 * Returns number of messages copied into out_msgs buffer. */
int shm_ipc_collect_new(ShmContext *ctx, Message *out_msgs, int max_msgs);

/* Leaves the chat room, releases claimed slot, and cleans up resources */
void shm_ipc_leave(ShmContext *ctx);

#endif /* SHM_IPC_H */
