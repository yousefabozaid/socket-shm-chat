/* ============================================================================
 * shm_chat/shm_ipc.c - Shared Memory & Semaphore IPC Implementation
 *
 * PURPOSE:
 *   Implements a multi-process, serverless chat system. Every participant
 *   attaches to a POSIX shared memory ring buffer (/oschat_shm) and synchronizes
 *   using POSIX named semaphores (/oschat_lock and /oschat_notify_X).
 *
 * THREAD & PROCESS MODEL:
 *   - Each participant is an independent operating system process.
 *   - Inside each process:
 *       * Main Thread: Owns the UI and writes new messages via shm_ipc_send().
 *       * Receiver Thread: Blocks on its assigned notify semaphore in
 *         shm_ipc_wait_notify(), wakes up when new messages arrive, and
 *         copies them from the shared ring buffer via shm_ipc_collect_new().
 *
 * SYNCHRONIZATION DESIGN:
 *   - /oschat_lock (binary semaphore, initial value 1):
 *     Guarantees mutual exclusion for all reads and writes to SharedChat.
 *   - /oschat_notify_0 .. _9 (counting semaphores, initial value 0):
 *     Private wakeup channels for each user slot, eliminating busy-waiting.
 *
 * RECOMMENDED READING ORDER:
 *   1. shm_ipc_join()        - Setup, mapping, and slot acquisition.
 *   2. shm_ipc_send()        - Ring buffer write and peer notification.
 *   3. shm_ipc_collect_new() - Unread message retrieval under lock.
 *   4. shm_ipc_leave()       - Slot deallocation and local resource unmapping.
 *   5. shm_ipc_reset()       - System-wide resource unlinking for crash recovery.
 * ============================================================================
 */

#include "shm_ipc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>

/* Robust helper to wait on a semaphore while handling EINTR signals */
static int safe_sem_wait(sem_t *sem)
{
    while (sem_wait(sem) != 0) {
        if (errno == EINTR) {
            /* LEARN: signal interruptions in blocking system calls.
             * POSIX calls can return -1 with errno == EINTR when interrupted
             * by signals (e.g. window resizing, profiler, job control).
             * We must retry rather than failing or proceeding without the lock. */
            continue;
        }
        return -1;
    }
    return 0;
}

/* Format the named semaphore identifier for a given user slot */
static void get_notify_sem_name(int slot, char *buffer, size_t buflen)
{
    snprintf(buffer, buflen, "%s%d", SEM_NOTIFY_BASE, slot);
}

/* Reset all shared memory and semaphore objects in the system */
int shm_ipc_reset(void)
{
    printf("[shm_ipc] Unlinking shared memory '%s'...\n", SHM_NAME);
    shm_unlink(SHM_NAME);

    printf("[shm_ipc] Unlinking lock semaphore '%s'...\n", SEM_LOCK_NAME);
    sem_unlink(SEM_LOCK_NAME);

    for (int i = 0; i < MAX_USERS; i++) {
        char sem_name[64];
        get_notify_sem_name(i, sem_name, sizeof(sem_name));
        sem_unlink(sem_name);
    }

    printf("[shm_ipc] System-wide IPC reset complete.\n");
    return 0;
}

/* Initialize IPC resources, attach shared memory, and claim a user slot */
int shm_ipc_join(ShmContext *ctx)
{
    if (!ctx) return -1;
    memset(ctx, 0, sizeof(ShmContext));
    ctx->my_slot = -1;

    /* LEARN: named semaphores & initialization race avoidance.
     * sem_open with O_CREAT sets the initial value ONLY if the semaphore did
     * not already exist. If it already exists, O_CREAT is ignored and the
     * existing semaphore is opened. This eliminates race conditions where two
     * processes might attempt to initialize a semaphore simultaneously. */
    ctx->lock_sem = sem_open(SEM_LOCK_NAME, O_CREAT, 0600, 1);
    if (ctx->lock_sem == SEM_FAILED) {
        perror("[shm_ipc] sem_open failed for lock semaphore");
        return -1;
    }

    for (int i = 0; i < MAX_USERS; i++) {
        char sem_name[64];
        get_notify_sem_name(i, sem_name, sizeof(sem_name));
        ctx->notify_sems[i] = sem_open(sem_name, O_CREAT, 0600, 0);
        if (ctx->notify_sems[i] == SEM_FAILED) {
            perror("[shm_ipc] sem_open failed for notify semaphore");
            /* Close previously opened semaphores */
            for (int j = 0; j < i; j++) {
                sem_close(ctx->notify_sems[j]);
            }
            sem_close(ctx->lock_sem);
            return -1;
        }
    }

    /* LEARN: mutual exclusion during bootstrapping.
     * We acquire /oschat_lock before opening and mapping shared memory to avoid
     * race conditions during initial truncation, zeroing, and slot assignment. */
    if (safe_sem_wait(ctx->lock_sem) != 0) {
        perror("[shm_ipc] sem_wait failed on lock semaphore");
        goto fail_close_sems;
    }

    /* LEARN: POSIX shared memory (shm_open).
     * shm_open creates or opens a kernel-backed shared memory object represented
     * as a file descriptor. Unlike standard files, it resides in tmpfs (RAM). */
    ctx->shm_fd = shm_open(SHM_NAME, O_RDWR | O_CREAT, 0600);
    if (ctx->shm_fd < 0) {
        perror("[shm_ipc] shm_open failed");
        sem_post(ctx->lock_sem);
        goto fail_close_sems;
    }

    /* Check if this is the first process creating the memory object */
    struct stat shm_stat;
    if (fstat(ctx->shm_fd, &shm_stat) < 0) {
        perror("[shm_ipc] fstat failed on shm_fd");
        sem_post(ctx->lock_sem);
        close(ctx->shm_fd);
        goto fail_close_sems;
    }

    if (shm_stat.st_size == 0) {
        /* LEARN: ftruncate() allocates physical backing storage in RAM. */
        if (ftruncate(ctx->shm_fd, sizeof(SharedChat)) < 0) {
            perror("[shm_ipc] ftruncate failed");
            sem_post(ctx->lock_sem);
            close(ctx->shm_fd);
            goto fail_close_sems;
        }
    }

    /* LEARN: mmap() maps the shared object into the process's virtual address space.
     * MAP_SHARED ensures modifications are visible across all participating processes. */
    ctx->shm_ptr = (SharedChat *)mmap(NULL, sizeof(SharedChat),
                                      PROT_READ | PROT_WRITE,
                                      MAP_SHARED, ctx->shm_fd, 0);
    if (ctx->shm_ptr == MAP_FAILED) {
        perror("[shm_ipc] mmap failed");
        sem_post(ctx->lock_sem);
        close(ctx->shm_fd);
        goto fail_close_sems;
    }

    /* Initialize shared memory structure if it has not been initialized yet */
    if (ctx->shm_ptr->magic != SHM_MAGIC) {
        memset(ctx->shm_ptr, 0, sizeof(SharedChat));
        ctx->shm_ptr->magic = SHM_MAGIC;
        ctx->shm_ptr->next_seq = 0;
    }

    /* LEARN: zombie / dead process detection and recovery.
     * If a process crashed (e.g. kill -9), its slot in users[] would stay claimed.
     * We use kill(pid, 0) which performs error checking without sending a signal.
     * If it returns -1 with ESRCH, the process no longer exists and we reclaim the slot. */
    pid_t my_pid = getpid();
    for (int i = 0; i < MAX_USERS; i++) {
        pid_t p = ctx->shm_ptr->users[i];
        if (p > 0 && p != my_pid) {
            if (kill(p, 0) == -1 && errno == ESRCH) {
                printf("[shm_ipc] Reclaiming abandoned slot %d (dead PID %d)\n", i, (int)p);
                ctx->shm_ptr->users[i] = 0;
            }
        }
    }

    /* Claim an available slot */
    int assigned_slot = -1;
    for (int i = 0; i < MAX_USERS; i++) {
        if (ctx->shm_ptr->users[i] == 0) {
            assigned_slot = i;
            ctx->shm_ptr->users[i] = my_pid;
            break;
        }
    }

    if (assigned_slot == -1) {
        /* Room is completely full */
        sem_post(ctx->lock_sem);
        munmap(ctx->shm_ptr, sizeof(SharedChat));
        close(ctx->shm_fd);
        for (int i = 0; i < MAX_USERS; i++) {
            sem_close(ctx->notify_sems[i]);
        }
        sem_close(ctx->lock_sem);
        return -2; /* Room full */
    }

    ctx->my_slot = assigned_slot;

    /* Drain any leftover notification signals on this claimed slot */
    while (sem_trywait(ctx->notify_sems[assigned_slot]) == 0);

    /* Start reading messages from the current next_seq */
    ctx->my_next = ctx->shm_ptr->next_seq;

    /* Release lock */
    sem_post(ctx->lock_sem);
    return 0;

fail_close_sems:
    for (int i = 0; i < MAX_USERS; i++) {
        sem_close(ctx->notify_sems[i]);
    }
    sem_close(ctx->lock_sem);
    return -1;
}

/* Transmit a message to the shared ring buffer and signal active peers */
int shm_ipc_send(ShmContext *ctx, const char *line)
{
    if (!ctx || !ctx->shm_ptr || ctx->my_slot < 0 || !line) return -1;

    /* LEARN: critical section for shared memory mutation.
     * We must hold the lock while writing to the ring buffer and updating next_seq. */
    if (safe_sem_wait(ctx->lock_sem) != 0) {
        perror("[shm_ipc] sem_wait lock failed in send");
        return -1;
    }

    unsigned long seq = ctx->shm_ptr->next_seq;
    int ring_idx = (int)(seq % RING_SIZE);

    /* Copy message data into ring slot */
    snprintf(ctx->shm_ptr->ring[ring_idx].line, sizeof(ctx->shm_ptr->ring[ring_idx].line), "%s", line);
    ctx->shm_ptr->ring[ring_idx].sender = ctx->my_slot;

    /* LEARN: sequence ordering & circular buffer wrap-around.
     * next_seq monotonically increases. Writers overwrite the oldest slot
     * without blocking slow readers, prioritizing system availability over backpressure. */
    ctx->shm_ptr->next_seq++;

    /* Wake up all other active participants */
    for (int i = 0; i < MAX_USERS; i++) {
        if (i != ctx->my_slot && ctx->shm_ptr->users[i] != 0) {
            /* Post to user i's private notification semaphore */
            sem_post(ctx->notify_sems[i]);
        }
    }

    sem_post(ctx->lock_sem);
    return 0;
}

/* Wait on the private notification semaphore of this user slot */
int shm_ipc_wait_notify(ShmContext *ctx)
{
    if (!ctx || ctx->my_slot < 0) return -1;
    return safe_sem_wait(ctx->notify_sems[ctx->my_slot]);
}

/* Wake up a specific user's notification semaphore (e.g. self-wake on exit) */
void shm_ipc_post_notify(ShmContext *ctx, int slot)
{
    if (!ctx || slot < 0 || slot >= MAX_USERS) return;
    sem_post(ctx->notify_sems[slot]);
}

/* Collect newly written messages from the ring buffer */
int shm_ipc_collect_new(ShmContext *ctx, Message *out_msgs, int max_msgs)
{
    if (!ctx || !ctx->shm_ptr || !out_msgs || max_msgs <= 0) return 0;

    if (safe_sem_wait(ctx->lock_sem) != 0) {
        return 0;
    }

    unsigned long current_seq = ctx->shm_ptr->next_seq;

    /* LEARN: ring buffer overflow handling.
     * If the reader fell behind by more than RING_SIZE messages,
     * older unread messages have already been overwritten.
     * We skip directly to the oldest message still present in the buffer. */
    if (current_seq > RING_SIZE && ctx->my_next < (current_seq - RING_SIZE)) {
        ctx->my_next = current_seq - RING_SIZE;
    }

    int collected = 0;
    while (ctx->my_next < current_seq && collected < max_msgs) {
        int idx = (int)(ctx->my_next % RING_SIZE);

        /* Only copy messages written by peers (local messages were added directly) */
        if (ctx->shm_ptr->ring[idx].sender != ctx->my_slot) {
            snprintf(out_msgs[collected].line, sizeof(out_msgs[collected].line),
                     "%s", ctx->shm_ptr->ring[idx].line);
            out_msgs[collected].sender = ctx->shm_ptr->ring[idx].sender;
            collected++;
        }

        ctx->my_next++;
    }

    /* Release lock */
    sem_post(ctx->lock_sem);
    return collected;
}

/* Gracefully detach from shared memory and release slot */
void shm_ipc_leave(ShmContext *ctx)
{
    if (!ctx) return;

    /* LEARN: critical section for slot deallocation.
     * We mark our slot as 0 under /oschat_lock so other processes can claim it. */
    if (ctx->lock_sem && ctx->lock_sem != SEM_FAILED) {
        if (safe_sem_wait(ctx->lock_sem) == 0) {
            if (ctx->shm_ptr && ctx->shm_ptr != MAP_FAILED && ctx->my_slot >= 0 && ctx->my_slot < MAX_USERS) {
                ctx->shm_ptr->users[ctx->my_slot] = 0;
            }
            sem_post(ctx->lock_sem);
        }
    }

    /* Unmap shared memory from this process's address space */
    if (ctx->shm_ptr && ctx->shm_ptr != MAP_FAILED) {
        munmap(ctx->shm_ptr, sizeof(SharedChat));
        ctx->shm_ptr = NULL;
    }

    if (ctx->shm_fd >= 0) {
        close(ctx->shm_fd);
        ctx->shm_fd = -1;
    }

    /* Close semaphore handles in this process.
     * LEARN: sem_close vs sem_unlink.
     * We close local descriptors here, but DO NOT unlink on normal exit,
     * because other active chat processes are still running and using them! */
    for (int i = 0; i < MAX_USERS; i++) {
        if (ctx->notify_sems[i] && ctx->notify_sems[i] != SEM_FAILED) {
            sem_close(ctx->notify_sems[i]);
            ctx->notify_sems[i] = NULL;
        }
    }

    if (ctx->lock_sem && ctx->lock_sem != SEM_FAILED) {
        sem_close(ctx->lock_sem);
        ctx->lock_sem = NULL;
    }

    ctx->my_slot = -1;
}
