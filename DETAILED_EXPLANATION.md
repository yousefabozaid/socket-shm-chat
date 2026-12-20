# Detailed Code Explanation (Non-GUI Logic)

This document explains the non-GUI code of both applications and is divided into **5 parts**:

| Part | Topic | Files |
|---|---|---|
| **Part 1** | System overview & shared building blocks | `common/chat_ui.h` (API only), `socket_chat/net_common.h` |
| **Part 2** | TCP socket server | `socket_chat/server.c` |
| **Part 3** | TCP socket client | `socket_chat/client.c` |
| **Part 4** | Shared-memory IPC layer | `shm_chat/shm_ipc.h`, `shm_chat/shm_ipc.c` |
| **Part 5** | Shared-memory chat app + comparison | `shm_chat/shm_chat.c` |

The shared GUI module (`common/chat_ui.*`) is treated as a black box. Only the parts the chat logic depends on are referenced:

- `ChatLog` — thread-safe chat history buffer with `chatlog_init`, `chatlog_add`, `chatlog_destroy`
- `chat_ui_run(title, &log, on_send, ctx)` — runs the UI on the main thread and invokes `on_send(text, ctx)` when the user submits a message

---

# Part 1 — System Overview & Shared Building Blocks

## 1.1 Architecture of the two systems

**Part A — TCP Socket Chat**

```
client.c  ──TCP──►  server.c  ──TCP──►  other clients
 (GUI +              (console,
  rx thread)         1 thread per client)
```

A centralized server accepts up to 10 clients, one worker thread per client, and broadcasts every received line to all other clients.

**Part B — Shared-Memory Chat**

```
Process A ──┐                       ┌── /oschat_notify_0
Process B ──┼── /oschat_shm (mmap) ──┼── /oschat_lock (binary sem)
Process C ──┘                       └── /oschat_notify_1..9
```

Serverless: every process `mmap`s the same RAM object and synchronizes with POSIX named semaphores.

## 1.2 Common constraints

Both systems share the same limits defined in `common/chat_ui.h` / `net_common.h`:

| Constant | Value | Meaning |
|---|---|---|
| `MAX_NAME` | 24 | username incl. `'\0'` |
| `MAX_TEXT` | 201 | 200 chars + `'\0'` |
| `MAX_LINE` | 256 | `"name: text"` line incl. `'\0'` |
| `MAX_CLIENTS` / `MAX_USERS` | 10 | maximum simultaneous participants |
| `DEFAULT_PORT` | 5000 | default TCP port |

## 1.3 `net_common.h` — shared networking definitions

- **Constants:** `DEFAULT_PORT 5000`, `MAX_CLIENTS 10`, `MAX_NAME 24`, `MAX_TEXT 201`, `MAX_LINE 256`.
- **`send_all(int fd, const void *buf, size_t len)`** — a loop around `send()`:
  - TCP is a byte stream, so a single `send()` may write fewer bytes than requested (partial write). The function advances a pointer by `total_sent` until everything is sent or an error occurs.
  - `MSG_NOSIGNAL` prevents `SIGPIPE` (which would kill the process) when the peer has closed; instead `send()` returns `-1` with `EPIPE`.
  - `EINTR` (interrupted by a signal) is retried.
  - Returns total bytes sent, or `-1` on failure. This is used by both server broadcasts and the client's outgoing messages.

---

# Part 2 — TCP Socket Server (`socket_chat/server.c`)

## 2.1 Global state

```c
static int g_clients[MAX_CLIENTS];                    // socket fd per slot, -1 = free
static pthread_mutex_t g_clients_lock = PTHREAD_MUTEX_INITIALIZER;
```

`g_clients_lock` protects *all* reads/writes of `g_clients[]`, because every client worker thread and the accept loop touch this array concurrently.

## 2.2 `main()` — setup and accept loop

1. **Argument parsing:** port from `argv[1]` or default 5000; validates `1..65535`.
2. **Initialize slots** to `-1`.
3. **`socket(AF_INET, SOCK_STREAM, 0)`** creates an IPv4 TCP socket.
4. **`setsockopt(SO_REUSEADDR, 1)`** lets the server restart immediately even if the old socket is in `TIME_WAIT`.
5. **`bind()`** to `INADDR_ANY:port` (`0.0.0.0` = all interfaces), port converted with `htons`.
6. **`listen(fd, MAX_CLIENTS)`** puts the socket in passive mode with a backlog of 10.
7. **Accept loop (forever):**
   - `accept()` blocks until a new client completes the TCP handshake and returns a new connected descriptor + the client address.
   - `EINTR` → retry; other errors → break and close the listening socket.
   - **Find a free slot under the mutex.** If none:
     - send `"[Server] Room is full. Disconnecting.\n"` to the client, `close()` it, and continue serving others. This is how the 11th client is politely refused.
   - **Allocate `ClientContext` on the heap** (`slot`, `fd`, dotted IPv4 via `inet_ntop`, client port via `ntohs`). Heap allocation is essential: a stack variable's address would be invalid/racy once the loop iterates again.
   - **`pthread_create(..., client_thread, ctx)`** then **`pthread_detach(tid)`** so the thread's resources are reclaimed automatically and main never needs `pthread_join`.
   - Every failure path (malloc/pthread failure) rolls back: resets the slot under lock, closes the fd, frees `ctx`.

## 2.3 `client_thread(void *arg)` — one thread per connected client

1. Copies `slot`, `fd`, IP, port out of `ctx`, then `free(ctx)`.
2. **Read stream setup:** `dup(fd)` creates a second descriptor for the same socket, and `fdopen(read_fd, "r")` wraps it in a `FILE *`.
   - Why? TCP delivers an unstructured byte stream — messages can be fragmented or coalesced. `fgets()` plus stdio buffering extracts **newline-delimited frames** cleanly. Duplicating means the worker can keep using the original `fd` for closure/logging independently.
3. **Read loop** (`fgets` into a `MAX_LINE + 32` buffer):
   - Strips trailing `\r` and `\n`.
   - Skips empty lines.
   - Truncates anything longer than `MAX_LINE` (defensive bounds check).
   - Logs to stdout and re-adds `\n`, producing `out_frame`.
   - Calls **`broadcast(out_frame, out_len, fd)`** — note the sender's own `fd` is excluded, so the sender does not receive its own message back (the client does optimistic local echo instead).
4. When `fgets` returns `NULL` (client closed / error), `fclose(rx_stream)` closes the duplicated fd.
5. **Cleanup** (`cleanup:` label): under `g_clients_lock`, set `g_clients[slot] = -1`, then `close(fd)` and log the departure.

## 2.4 `broadcast(const char *msg, size_t len, int sender_fd)`

- Locks `g_clients_lock`, iterates all 10 slots, and calls `send_all` for every active fd except `sender_fd`.
- The lock guarantees nobody closes/frees a slot while it's being used, preventing `EBADF`/races.
- **Tradeoff (noted in the code):** performing blocking `send_all` while holding the lock means one slow/stalled client can delay broadcasting to everyone. A production design would use non-blocking sockets and per-client send queues, but for ≤10 clients this is simple and correct.
- If `send_all` fails for a target, it logs but does not immediately remove that client; its own reader thread will see EOF and clean it up.

---

# Part 3 — TCP Socket Client (`socket_chat/client.c`)

## 3.1 `ClientContext` (shared between UI and receiver threads)

```c
int socket_fd; char name[MAX_NAME]; ChatLog *log;
```

## 3.2 `main()`

1. **Arguments:** `client <server_ip> <name> [port]`; validates count, port range, and name length `< MAX_NAME`.
2. **Socket and address setup:**
   - `socket(AF_INET, SOCK_STREAM, 0)`.
   - `inet_pton(AF_INET, server_ip, &sin_addr)` converts the text IP to binary; failure = invalid IPv4.
   - `htons(port)`.
3. **`connect()`** performs the TCP three-way handshake; failure (server down/blocked) exits with an error.
4. **Initialize `ChatLog`** and add a welcome line (`"* Connected to ..."`).
5. Fill `ClientContext`, then **start `receiver_thread`** with `pthread_create`. On failure: close socket, destroy log, exit.
6. **`chat_ui_run(title, &chat_log, on_send, &ctx)`** runs the GUI on the main thread, blocking until the window closes.
7. **Shutdown sequence:**
   - **`shutdown(sock_fd, SHUT_RDWR)`** — forces EOF/error on the socket so the receiver thread's blocking `fgets()` wakes up immediately instead of hanging.
   - **`pthread_join(rx_thread)`** waits for the receiver to finish (so it can no longer touch `ChatLog`).
   - `close(sock_fd)`, `chatlog_destroy(&chat_log)`.

## 3.3 `receiver_thread(void *arg)`

1. `dup(ctx->socket_fd)` + `fdopen(read_fd, "r")` to get a buffered `FILE *` for the socket.
2. Loops on **`fgets()`** (blocking until `\n` or EOF):
   - Strips `\r\n`, skips empty lines.
   - **`chatlog_add(ctx->log, rx_buffer)`** — `ChatLog` is internally mutex-protected, so this is safe while the UI thread reads `ChatLog` at 60 FPS.
3. On EOF/error, adds `"* disconnected from server"`, closes the stream, and returns.
4. Running this blocking loop off the main thread is the key design point: the UI never blocks on I/O.

## 3.4 `on_send(const char *text, void *user_data)` (called from the UI thread)

1. Ignores NULL/empty text.
2. Builds `full_line = "<name>: <text>"` with `snprintf` (bounds-safe).
3. Appends the trailing `\n` to form `wire_frame` (the server's line protocol).
4. **Optimistic local echo:** `chatlog_add(ctx->log, full_line)` immediately, because the server does not echo back to the sender. Avoids waiting for the round trip.
5. **`send_all(ctx->socket_fd, wire_frame, frame_len)`**; on failure adds an error line.

**Data races to be aware of:** `on_send` (main thread) and `receiver_thread` both use `socket_fd`, but only the receiver reads from its duplicate and only main writes via `send_all`; POSIX allows concurrent send/receive on one socket. `ChatLog` handles the cross-thread buffer access.

---

# Part 4 — Shared-Memory IPC Layer (`shm_chat/shm_ipc.h`, `shm_chat/shm_ipc.c`)

## 4.1 Data model (`shm_ipc.h`)

```c
#define MAX_USERS 10
#define RING_SIZE 100
#define SHM_MAGIC 0x4F534348U   /* 'OSCH' */
```

```c
typedef struct { char line[MAX_LINE]; int sender; } Message;

typedef struct {
    unsigned int  magic;             // initialized marker
    unsigned long next_seq;          // total messages ever written
    pid_t         users[MAX_USERS];  // 0 = free, else PID
    Message       ring[RING_SIZE];   // message n lives at n % RING_SIZE
} SharedChat;

typedef struct {
    int shm_fd;                      // fd from shm_open
    SharedChat *shm_ptr;             // mmap'd pointer
    sem_t *lock_sem;                 // /oschat_lock
    sem_t *notify_sems[MAX_USERS];   // /oschat_notify_0..9
    int my_slot;                     // our slot in users[]
    unsigned long my_next;           // next ring index we haven't consumed
} ShmContext;
```

The ring buffer is indexed by **global sequence number modulo 100**, so wraparound is automatic; `next_seq` is never reset (except at full reset) and tells readers how far behind/ahead they are.

## 4.2 Helpers (`shm_ipc.c`)

- **`safe_sem_wait(sem)`** — wraps `sem_wait` retrying on `EINTR`; needed because signals (resize, profiler, job control) can interrupt blocking POSIX calls.
- **`get_notify_sem_name(slot, buf, len)`** — formats `/oschat_notify_<slot>`.

## 4.3 `shm_ipc_reset()`

Unlinks (removes from the kernel namespace) `/oschat_shm`, `/oschat_lock`, and all 10 notify semaphores. Used for crash recovery/cleanup. Note it removes objects that other live processes may hold open; intended to be run when no chat is active.

## 4.4 `shm_ipc_join(ShmContext *ctx)` — attach and claim a slot

Step by step:

1. Zero `ctx`, set `my_slot = -1`.
2. **Open the lock semaphore:** `sem_open("/oschat_lock", O_CREAT, 0600, 1)`. Initial value 1 only applies if it didn't exist; if it already exists, `O_CREAT` is ignored and the existing object is opened — this avoids an initialization race between concurrent starts.
3. **Open all 10 notify semaphores** with initial value `0`. On any failure, close previously opened ones and the lock, return `-1`.
4. **`safe_sem_wait(lock_sem)`** — hold the global lock *before* touching shared memory, so first-time creation/truncation/zeroing/slot assignment cannot race between simultaneous joiners.
5. **`shm_open("/oschat_shm", O_RDWR|O_CREAT, 0600)`** — creates/opens a kernel-backed RAM object returning a file descriptor (lives in tmpfs).
6. **`fstat`** to check `st_size`:
   - If `0`, **`ftruncate(fd, sizeof(SharedChat))`** to allocate the physical backing size. This is only done by the creator; existing objects already have a nonzero size.
7. **`mmap(NULL, sizeof(SharedChat), PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0)`** — maps the object into this process's address space. `MAP_SHARED` is what makes writes visible to every other process mapping the same object. If `mmap` fails, release everything and bail.
8. **One-time initialization:** if `shm_ptr->magic != SHM_MAGIC`, `memset` the whole struct to zero, set `magic = SHM_MAGIC`, `next_seq = 0`. The magic value distinguishes a freshly created segment (whose bytes are zero) from an initialized one.
9. **Zombie/dead-process reclamation:** for every slot whose `pid > 0` and `!= getpid()`, call `kill(pid, 0)`.
   - `kill(pid, 0)` sends no signal; it only checks existence/permission.
   - Return `-1` with `errno == ESRCH` → the process no longer exists → set `users[i] = 0`. This recovers slots from processes killed with `kill -9`.
   - (Note: PIDs can theoretically be reused, and `EPERM` would mean "exists but not ours", which is not reclaimed — appropriate.)
10. **Claim a slot:** find the first `users[i] == 0`, set it to our PID, record `my_slot`. If none, **room full**: release lock, `munmap`, `close`, close all semaphores, return **`-2`** (distinct code so `main` can print "room is full").
11. **Drain stale notifications** on our claimed slot: `while (sem_trywait(notify_sems[slot]) == 0);` — clears any leftover `sem_post`s from a previous occupant of this slot so we don't wake spuriously.
12. **Set `my_next = shm_ptr->next_seq`** — new user only sees messages posted *after* joining; history is not replayed.
13. **Release lock** and return `0`.

Error paths use `fail_close_sems:` to close handles; intermediate failures explicitly `sem_post(lock_sem)` so the lock is never left held.

## 4.5 `shm_ipc_send(ShmContext *ctx, const char *line)` — publish a message

1. Validate arguments (`shm_ptr`, `my_slot >= 0`, non-null line).
2. **Wait on `lock_sem`** (entering the critical section).
3. Compute `seq = next_seq`, `ring_idx = seq % RING_SIZE`.
4. Copy the line into `ring[ring_idx].line` (bounded `snprintf`) and set `.sender = my_slot`.
5. **`next_seq++`** — monotonically increasing sequence.
   - If a reader is more than 100 messages behind, the writer simply overwrites the oldest slot; no blocking, availability over backpressure.
6. **Notify all other active peers:** for each slot `i != my_slot` with `users[i] != 0`, `sem_post(notify_sems[i])` (each peer's counting semaphore increments).
7. **`sem_post(lock_sem)`** and return.

Notice only *other* peers are notified because the sender already added the message to its own `ChatLog` locally (see `on_send` in Part 5).

## 4.6 `shm_ipc_wait_notify(ctx)`

Calls `safe_sem_wait(notify_sems[my_slot])` — blocking sleep until someone posts to our private semaphore. Zero CPU while idle. Used by the receiver thread.

## 4.7 `shm_ipc_post_notify(ctx, slot)`

`sem_post(notify_sems[slot])` — used by the main thread to wake our own receiver at exit. (Not protected by lock; posting a semaphore is atomic.)

## 4.8 `shm_ipc_collect_new(ctx, out_msgs, max_msgs)` — fetch unread messages

1. Validate args.
2. **Wait on `lock_sem`** (readers also need mutual exclusion to see a consistent ring).
3. `current_seq = next_seq`.
4. **Overflow handling:** if `current_seq > RING_SIZE` and `my_next < current_seq - RING_SIZE`, the reader missed messages that were overwritten; jump `my_next = current_seq - RING_SIZE` (the oldest still present).
5. Loop while `my_next < current_seq && collected < max_msgs`:
   - `idx = my_next % RING_SIZE`.
   - **Skip messages where `sender == my_slot`** — those are our own messages already echoed locally.
   - Copy `line` and `sender` into `out_msgs[collected++]`.
   - `my_next++`.
6. **Release lock**, return `collected`.

Important detail: `my_next` advances over *own* messages too (they are skipped in the copy, not in the index advance), so the reader's cursor stays aligned with `next_seq`.

## 4.9 `shm_ipc_leave(ctx)` — detach cleanly

1. Under `lock_sem`, set `users[my_slot] = 0` (if mapping/slot valid), release lock — **slot release is protected** so another joining process sees a consistent table.
2. `munmap(shm_ptr, sizeof(SharedChat))`, set pointer NULL.
3. `close(shm_fd)`.
4. **`sem_close()`** all notify semaphores and the lock semaphore. Crucially, it does **not** `sem_unlink` or `shm_unlink`: those remove the kernel objects globally, which would destroy the channel for other active participants. Unlinking is only done by `--reset`.
5. Set `my_slot = -1`.

---

# Part 5 — Shared-Memory Chat App (`shm_chat/shm_chat.c`) & Comparison

## 5.1 `ShmApp`

```c
typedef struct {
    ShmContext ipc;
    char name[MAX_NAME];
    ChatLog *log;
    atomic_int running;   // shared stop flag between threads
} ShmApp;
```

## 5.2 `main(int argc, char *argv[])`

1. Requires at least one argument; usage message otherwise.
2. **`--reset` flag:** calls `shm_ipc_reset()` and exits 0.
3. Otherwise treat `argv[1]` as the user name; validate length `1 .. MAX_NAME-1`.
4. Zero `ShmApp`, copy name, `atomic_init(&running, 1)`.
5. **`shm_ipc_join(&app.ipc)`**:
   - `-2` → "Chat room is full! Maximum 10..." exit failure.
   - other nonzero → generic error suggesting `--reset` if a previous session crashed.
   - On success prints slot and PID.
6. **`chatlog_init(&chat_log)`**, store `&chat_log` in `app`, add banner: `"* Joined shared memory chat as '<name>' (Slot N)"`.
7. **Spawn `receiver_thread`** with `pthread_create`. On failure: `shm_ipc_leave`, `chatlog_destroy`, exit.
8. Build window title and call **`chat_ui_run(window_title, &chat_log, on_send, &app)`** on the main thread (blocks until window closes).
9. **Shutdown:**
   - `atomic_store(&app.running, 0)` — tells receiver loop to stop.
   - **`shm_ipc_post_notify(&app.ipc, app.ipc.my_slot)`** — wakes the receiver if it's blocked in `sem_wait`. Without this, `pthread_join` would hang forever.
   - `pthread_join(rx_tid)` — wait for receiver to exit before touching shared state.
   - **`shm_ipc_leave`** releases the slot and closes local handles; `chatlog_destroy`; print clean exit.

## 5.3 `receiver_thread(void *arg)`

Allocates on stack: `Message batch[RING_SIZE]`.

```c
while (atomic_load(&app->running)) {
    res = shm_ipc_wait_notify(&app->ipc);
    if (res != 0) continue;                 // retry on error/interrupt
    if (!atomic_load(&app->running)) break; // shutdown requested
    count = shm_ipc_collect_new(&app->ipc, batch, RING_SIZE);
    for i in 0..count: chatlog_add(app->log, batch[i].line);
}
```

- Blocks on our private notification semaphore (zero CPU while idle).
- On each wake it drains **all** unread peer messages in one locked batch (up to 100), then appends each to the thread-safe `ChatLog`.
- The double check of `running` handles the race where a notify and the shutdown flag arrive together.

## 5.4 `on_send(const char *text, void *user_data)` (called from UI thread)

1. Ignores NULL/empty.
2. Formats `"<name>: <text>"` into `full_line` (bounded).
3. **Local echo:** `chatlog_add(app->log, full_line)` immediately.
4. **`shm_ipc_send(&app->ipc, full_line)`**: writes to the ring and posts peers' semaphores. On failure adds `"* error: failed to write message to shared memory"`.

## 5.5 Cross-cutting comparison

| Aspect | Socket Chat | Shared-Memory Chat |
|---|---|---|
| Topology | Central server (TCP/IP) | Peer-to-peer on one host via POSIX shm |
| Message transport | Newline-delimited frames over `SOCK_STREAM` | `Message` entries in a 100-slot ring in RAM |
| Delivery | Server broadcasts under a mutex | Sender writes ring + posts each peer's semaphore |
| Blocking wait | `fgets()` on receiver thread | `sem_wait()` on receiver thread |
| Sync primitive | `pthread_mutex_t` (in-process) | Named `sem_t` (cross-process) + `pthread_mutex_t` inside `ChatLog` |
| Sender echo | Local echo; server excludes sender | Local echo; reader skips `sender == my_slot` |
| Capacity | 10 clients; server rejects 11th with a message | 10 slots; 11th returns `-2` and exits |
| Cleanup | `shutdown()` + `pthread_join` + `close` | slot zeroed under lock, `munmap`, `sem_close` (no unlink) |
| Crash artifacts | Connection just closes; kernel cleans up socket | Stale slot reclaimed via `kill(pid, 0) == ESRCH`; stale lock may need `--reset` |

## 5.6 Key correctness points

1. **Why `send_all` and `fdopen`/`fgets`:** TCP is a byte stream with no message boundaries and partial writes.
2. **Why heap-allocated `ClientContext` + detached threads:** avoids dangling pointer races and `join` management.
3. **Why the lock is held only around shared-memory mutation/read, not around `ChatLog` updates or UI calls:** keeps critical sections short and avoids deadlock.
4. **Why `mmap(MAP_SHARED)`:** only shared mappings propagate writes between independent processes.
5. **Why `sem_open(..., O_CREAT, ...)` is race-free for init:** the initial value is only applied on creation.
6. **Why `my_next` starts at `next_seq` and skips own messages:** new joiners don't replay history and should not duplicate their own echo.
7. **Ring overflow rule (`current_seq - RING_SIZE`):** prevents reading garbage/overwritten data when a reader lags.
8. **Shutdown handshake:** `running = 0` + self `sem_post` + `pthread_join` (shm), or `shutdown(SHUT_RDWR)` + `pthread_join` (socket), so receiver threads never block forever or touch freed state.
9. **`sem_close` vs `sem_unlink` / `close` vs `shm_unlink`:** close only local handles at normal exit; unlink only via `--reset`.
