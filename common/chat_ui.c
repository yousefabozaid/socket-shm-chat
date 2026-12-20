/* ============================================================================
 * common/chat_ui.c - Shared GUI Module for Socket and Shared-Memory Chat
 *
 * PURPOSE:
 *   Provides the chat log data structure and an immediate-mode GUI powered by
 *   raylib and raygui. Both the network client (Part A) and the shared-memory
 *   peer (Part B) share this interface, keeping presentation decoupled from IPC.
 *
 * THREAD CONCURRENCY MODEL:
 *   - Main Thread: Owns the raylib window context, processes input events,
 *     and drives the drawing loop inside chat_ui_run().
 *   - Background Thread: Receives incoming messages from the network socket or
 *     shared memory ring buffer and injects them via chatlog_add().
 *   - Thread Safety Rule: Only the main thread may ever invoke raylib/raygui APIs.
 *     Background threads interact with this module exclusively via chatlog_add().
 *
 * RECOMMENDED READING ORDER:
 *   1. chatlog_init()    - Initializes the log mutex and count.
 *   2. chatlog_destroy() - Cleans up synchronization primitives.
 *   3. chatlog_add()     - Thread-safe text wrapping and buffer insertion.
 *   4. chat_ui_run()     - Main GUI loop, key capture, and rendering.
 * ============================================================================
 */

#include "chat_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>

#include "raylib.h"
#include "raygui.h"

/* Dynamic wrapping column limit determined at runtime based on font metrics */
static int g_effective_wrap_cols = WRAP_COLS;

/* Hacker theme: black terminal, phosphor-green text. */
static const Color HACKER_BG     = {   0,   0,   0, 255 };
static const Color HACKER_PANEL  = {   0,  14,   0, 255 };
static const Color HACKER_GREEN  = {   0, 255,  65, 255 };
static const Color HACKER_DIM    = {   0, 145,  40, 255 };
static const Color HACKER_BORDER = {   0, 220,  70, 255 };

/* Load a monospace UI font, falling back to Raylib's default font. */
static Font load_ui_font(int size, bool *loaded)
{
    static const char *candidates[] = {
        "assets/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/truetype/jetbrains/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        NULL
    };

    *loaded = false;
    for (int i = 0; candidates[i] != NULL; i++) {
        if (!FileExists(candidates[i])) continue;
        Font font = LoadFontEx(candidates[i], size, NULL, 0);
        if (font.texture.id != 0) {
            *loaded = true;
            return font;
        }
    }
    return GetFontDefault();
}

/* Apply the black/green terminal style to raygui controls. */
static void apply_hacker_theme(void)
{
    int bg     = ColorToInt(HACKER_BG);
    int panel  = ColorToInt(HACKER_PANEL);
    int green  = ColorToInt(HACKER_GREEN);
    int dim    = ColorToInt(HACKER_DIM);
    int border = ColorToInt(HACKER_BORDER);

    /* Global defaults: black background, green text, green separator lines. */
    GuiSetStyle(DEFAULT, BACKGROUND_COLOR, bg);
    GuiSetStyle(DEFAULT, LINE_COLOR, border);
    GuiSetStyle(DEFAULT, TEXT_COLOR_NORMAL, green);
    GuiSetStyle(DEFAULT, TEXT_COLOR_FOCUSED, green);
    GuiSetStyle(DEFAULT, TEXT_COLOR_PRESSED, bg);
    GuiSetStyle(DEFAULT, TEXT_COLOR_DISABLED, dim);

    /* Text box: near-black fill, green border and green typing text. */
    GuiSetStyle(TEXTBOX, BORDER_COLOR_NORMAL, border);
    GuiSetStyle(TEXTBOX, BORDER_COLOR_FOCUSED, green);
    GuiSetStyle(TEXTBOX, BORDER_COLOR_PRESSED, green);
    GuiSetStyle(TEXTBOX, BASE_COLOR_NORMAL, panel);
    GuiSetStyle(TEXTBOX, BASE_COLOR_FOCUSED, bg);
    GuiSetStyle(TEXTBOX, BASE_COLOR_PRESSED, panel);
    GuiSetStyle(TEXTBOX, TEXT_COLOR_NORMAL, green);
    GuiSetStyle(TEXTBOX, TEXT_COLOR_FOCUSED, green);
    GuiSetStyle(TEXTBOX, TEXT_COLOR_PRESSED, green);
    GuiSetStyle(TEXTBOX, BORDER_WIDTH, 2);
    GuiSetStyle(TEXTBOX, TEXT_PADDING, 8);

    /* Send button: black body, green text; green fill when pressed. */
    GuiSetStyle(BUTTON, BORDER_COLOR_NORMAL, border);
    GuiSetStyle(BUTTON, BORDER_COLOR_FOCUSED, green);
    GuiSetStyle(BUTTON, BORDER_COLOR_PRESSED, green);
    GuiSetStyle(BUTTON, BASE_COLOR_NORMAL, panel);
    GuiSetStyle(BUTTON, BASE_COLOR_FOCUSED, bg);
    GuiSetStyle(BUTTON, BASE_COLOR_PRESSED, green);
    GuiSetStyle(BUTTON, TEXT_COLOR_NORMAL, green);
    GuiSetStyle(BUTTON, TEXT_COLOR_FOCUSED, green);
    GuiSetStyle(BUTTON, TEXT_COLOR_PRESSED, bg);
    GuiSetStyle(BUTTON, BORDER_WIDTH, 2);
}

/* Pick a stable, bright color for each username. */
static int color_for_line(const char *line)
{
    if (!line || line[0] == '*') {
        return ColorToInt(HACKER_DIM);
    }

    const char *sep = strstr(line, ": ");
    if (!sep || sep == line) {
        return ColorToInt(HACKER_DIM);
    }

    /* FNV-1a hash of the author name, then map it to a hue. */
    unsigned int hash = 2166136261u;
    for (const char *p = line; p < sep; p++) {
        hash ^= (unsigned char)*p;
        hash *= 16777619u;
    }

    float hue = (float)(hash % 360u);
    return ColorToInt(ColorFromHSV(hue, 0.80f, 1.0f));
}

/* Initialize chat log buffer and its synchronization mutex */
void chatlog_init(ChatLog *log)
{
    if (!log) return;
    log->count = 0;
    memset(log->lines, 0, sizeof(log->lines));
    memset(log->colors, 0, sizeof(log->colors));

    /* LEARN: thread synchronization primitive.
     * pthread_mutex_init initializes the mutex used to guard log->lines and
     * log->count from simultaneous mutations by reader/writer threads. */
    int rc = pthread_mutex_init(&log->lock, NULL);
    if (rc != 0) {
        fprintf(stderr, "pthread_mutex_init failed with error %d\n", rc);
        exit(EXIT_FAILURE);
    }
}

/* Destroy the chat log mutex */
void chatlog_destroy(ChatLog *log)
{
    if (!log) return;

    /* LEARN: resource reclamation.
     * Destroying an active or locked mutex causes undefined behavior.
     * pthread_mutex_destroy ensures system resources associated with the lock
     * are cleanly released when the window closes and chat ends. */
    int rc = pthread_mutex_destroy(&log->lock);
    if (rc != 0) {
        fprintf(stderr, "pthread_mutex_destroy failed with error %d\n", rc);
    }
}

/* Helper to insert a single wrapped slice into log->lines under lock */
static void chatlog_append_single_line_locked(ChatLog *log, const char *slice, size_t len, int color)
{
    if (len > (size_t)g_effective_wrap_cols) {
        len = (size_t)g_effective_wrap_cols;
    }

    /* If buffer is full, drop the oldest line (index 0) and shift newer lines up */
    if (log->count >= LOG_LINES) {
        /* LEARN: bounded memory management.
         * Shifting drops line 0 so the application never exceeds fixed bounds,
         * avoiding dynamic reallocation risks and memory fragmentation. */
        memmove(&log->lines[0], &log->lines[1], sizeof(log->lines[0]) * (LOG_LINES - 1));
        memmove(&log->colors[0], &log->colors[1], sizeof(log->colors[0]) * (LOG_LINES - 1));
        log->count = LOG_LINES - 1;
    }

    memcpy(log->lines[log->count], slice, len);
    log->lines[log->count][len] = '\0';
    log->colors[log->count] = color;
    log->count++;
}

/* Thread-safe function to split text into WRAP_COLS chunks and store in log */
void chatlog_add(ChatLog *log, const char *line)
{
    if (!log || !line) return;

    /* LEARN: critical section & race condition.
     * log->lines and log->count are accessed concurrently by the UI render thread
     * and one or more background receiver threads. Without acquiring log->lock,
     * simultaneous writes or reading while writing would cause data corruption
     * and tearing (a race condition). */
    int rc = pthread_mutex_lock(&log->lock);
    if (rc != 0) {
        fprintf(stderr, "pthread_mutex_lock failed: %d\n", rc);
        return;
    }

    size_t total_len = strlen(line);
    int color = color_for_line(line);
    if (total_len == 0) {
        chatlog_append_single_line_locked(log, "", 0, color);
    } else {
        size_t offset = 0;
        while (offset < total_len) {
            size_t chunk_len = total_len - offset;
            if (chunk_len > (size_t)g_effective_wrap_cols) {
                chunk_len = (size_t)g_effective_wrap_cols;
            }
            chatlog_append_single_line_locked(log, line + offset, chunk_len, color);
            offset += chunk_len;
        }
    }

    /* Exit the critical section */
    pthread_mutex_unlock(&log->lock);
}

/* Main GUI window and interaction loop */
void chat_ui_run(const char *title, ChatLog *log, SendFn on_send, void *ctx)
{
    const int screen_width = 800;
    const int screen_height = 600;

    /* Initialize Raylib graphics window */
    InitWindow(screen_width, screen_height, title);
    SetTargetFPS(60);

    /* Prevent the Escape key from closing the chat window abruptly */
    SetExitKey(KEY_NULL);

    /* Use a monospace font for the terminal look, if one is available. */
    bool custom_font_loaded = false;
    Font ui_font = load_ui_font(20, &custom_font_loaded);

    /* Configure Raygui default text size to 20 pixels */
    GuiSetFont(ui_font);
    GuiSetStyle(DEFAULT, TEXT_SIZE, 20);
    apply_hacker_theme();

    /* Check runtime font metrics to ensure wide lines fit within the display area */
    const int display_margin_x = 20;
    const int display_width = screen_width - (display_margin_x * 2); /* 760 px */
    char test_line[WRAP_COLS + 1];
    memset(test_line, 'W', WRAP_COLS);
    test_line[WRAP_COLS] = '\0';

    int measured_w = (int)MeasureTextEx(ui_font, test_line, 20, 0.0f).x;
    if (measured_w > display_width && measured_w > 0) {
        /* Adjust wrap columns downward if wide characters exceed available width */
        int avg_char_w = measured_w / WRAP_COLS;
        if (avg_char_w > 0) {
            g_effective_wrap_cols = display_width / avg_char_w;
            if (g_effective_wrap_cols < 20) g_effective_wrap_cols = 20;
        }
    }

    char input_buffer[MAX_TEXT] = { 0 };
    bool edit_mode = true;

    const Rectangle text_box_rect = { 20.0f, 540.0f, 640.0f, 40.0f };
    const Rectangle send_btn_rect = { 670.0f, 540.0f, 110.0f, 40.0f };
    const int line_spacing = 24;
    const int log_area_top = 20;
    const int log_area_bottom = 525;
    const int visible_lines_capacity = (log_area_bottom - log_area_top) / line_spacing;

    /* Main Raylib render loop */
    while (!WindowShouldClose()) {
        /* LEARN: event-driven user input vs blocking I/O.
         * The UI loop polls keyboard and mouse input non-blockingly at 60 FPS.
         * We detect Enter before passing control to GuiTextBox because raygui
         * toggles edit mode on Enter. */
        bool enter_pressed = (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER));
        bool send_button_clicked = false;

        /* We trigger a send action if Enter was pressed or if Send button is clicked */
        bool trigger_send = false;
        if (enter_pressed && edit_mode) {
            trigger_send = true;
        }

        /* Begin drawing phase */
        BeginDrawing();
        ClearBackground(GetColor(GuiGetStyle(DEFAULT, BACKGROUND_COLOR)));

        /* Draw a dark terminal panel for the chat log area */
        DrawRectangle(15, 15, screen_width - 30, log_area_bottom - 10, HACKER_PANEL);
        DrawRectangleLines(15, 15, screen_width - 30, log_area_bottom - 10, HACKER_DIM);

        /* LEARN: critical section during rendering.
         * We lock log->lock while reading log->count and log->lines to render.
         * Crucially, we NEVER hold this lock while calling on_send(), because
         * on_send() may call chatlog_add(), which would attempt to acquire the same
         * non-recursive mutex and deadlock the entire UI thread! */
        pthread_mutex_lock(&log->lock);

        int count = log->count;
        int start_idx = 0;
        if (count > visible_lines_capacity) {
            start_idx = count - visible_lines_capacity;
        }

        int draw_y = log_area_top;
        for (int i = start_idx; i < count; i++) {
            DrawTextEx(ui_font, log->lines[i],
                       (Vector2){ (float)display_margin_x, (float)draw_y },
                       20, 0.0f, GetColor(log->colors[i]));
            draw_y += line_spacing;
        }

        pthread_mutex_unlock(&log->lock);

        /* Render input controls */
        if (GuiTextBox(text_box_rect, input_buffer, MAX_TEXT, edit_mode)) {
            /* GuiTextBox returns true when editMode changes (e.g. user pressed enter) */
            edit_mode = !edit_mode;
        }

        if (GuiButton(send_btn_rect, "Send")) {
            send_button_clicked = true;
        }

        if (send_button_clicked) {
            trigger_send = true;
        }

        /* Process pending message send */
        if (trigger_send) {
            /* Check if message has non-whitespace characters */
            bool has_content = false;
            for (size_t i = 0; input_buffer[i] != '\0'; i++) {
                if (!isspace((unsigned char)input_buffer[i])) {
                    has_content = true;
                    break;
                }
            }

            if (has_content && on_send) {
                /* LEARN: lock inversion avoidance.
                 * Invoking on_send() outside any lock guarantees that callbacks
                 * performing I/O or local logging cannot produce deadlocks. */
                on_send(input_buffer, ctx);
            }

            /* Clear input box and maintain focus */
            input_buffer[0] = '\0';
            edit_mode = true;
        }

        /* Subtle CRT scanlines for the terminal look. */
        for (int y = 0; y < screen_height; y += 4) {
            DrawRectangle(0, y, screen_width, 1, Fade(HACKER_GREEN, 0.04f));
        }

        EndDrawing();
    }

    if (custom_font_loaded) {
        UnloadFont(ui_font);
    }

    CloseWindow();
}
