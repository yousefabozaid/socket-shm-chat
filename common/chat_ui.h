#ifndef CHAT_UI_H
#define CHAT_UI_H

#include <pthread.h>

#define MAX_NAME   24    /* includes the '\0' */
#define MAX_TEXT   201   /* 200 characters + '\0' */
#define MAX_LINE   256   /* "name: text" */
#define LOG_LINES  100
#define WRAP_COLS  60

/* ChatLog stores the recent history of chat lines.
 * Thread-safe: protected by an internal pthread_mutex_t. */
typedef struct {
    char lines[LOG_LINES][WRAP_COLS + 1];
    int colors[LOG_LINES];   /* packed 0xRRGGBBAA color per line */
    int count;
    pthread_mutex_t lock;
} ChatLog;

/* Callback invoked when the user submits a message via Enter or Send button */
typedef void (*SendFn)(const char *text, void *ctx);

/* Initialize ChatLog mutex and count */
void chatlog_init(ChatLog *log);

/* Add a new line into ChatLog; thread-safe, wraps long text and drops oldest lines */
void chatlog_add(ChatLog *log, const char *line);

/* Run the Raylib/Raygui UI event loop on the main thread */
void chat_ui_run(const char *title, ChatLog *log, SendFn on_send, void *ctx);

/* Clean up ChatLog mutex */
void chatlog_destroy(ChatLog *log);

#endif /* CHAT_UI_H */
