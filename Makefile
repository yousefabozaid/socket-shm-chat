# ==============================================================================
# Makefile - Two Chat Systems in C (Socket Chat & Shared Memory Chat)
# ==============================================================================

CC ?= gcc
CFLAGS ?= -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -g -pthread -Ithird_party -Icommon -I/usr/local/include

# Attempt to query raylib cflags and libs from pkg-config
RAYLIB_PKG := $(shell PKG_CONFIG_PATH="/usr/local/lib/pkgconfig:$(PKG_CONFIG_PATH)" pkg-config --cflags --libs raylib 2>/dev/null)
ifeq ($(strip $(RAYLIB_PKG)),)
    # Default fallback flags as specified in the implementation plan
    GUI_LDFLAGS = -L/usr/local/lib -lraylib -lGL -lm -lpthread -ldl -lrt -lX11
else
    # Append system deps too: a static libraylib.a needs X11/GL at link time.
    GUI_LDFLAGS = $(RAYLIB_PKG) -lGL -lm -lpthread -ldl -lrt -lX11
endif

# The server requires only pthread and no raylib
SERVER_LDFLAGS = -pthread

BUILD_DIR = build

OBJS_COMMON = $(BUILD_DIR)/raygui_impl.o $(BUILD_DIR)/chat_ui.o

.PHONY: all clean server client shm_chat

all: server client shm_chat

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/raygui_impl.o: third_party/raygui_impl.c third_party/raygui.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c third_party/raygui_impl.c -o $@

$(BUILD_DIR)/chat_ui.o: common/chat_ui.c common/chat_ui.h third_party/raygui.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c common/chat_ui.c -o $@

$(BUILD_DIR)/shm_ipc.o: shm_chat/shm_ipc.c shm_chat/shm_ipc.h common/chat_ui.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c shm_chat/shm_ipc.c -o $@

server: $(BUILD_DIR)/server

$(BUILD_DIR)/server: socket_chat/server.c socket_chat/net_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) socket_chat/server.c -o $@ $(SERVER_LDFLAGS)

client: $(BUILD_DIR)/client

$(BUILD_DIR)/client: socket_chat/client.c socket_chat/net_common.h $(OBJS_COMMON) | $(BUILD_DIR)
	$(CC) $(CFLAGS) socket_chat/client.c $(OBJS_COMMON) -o $@ $(GUI_LDFLAGS)

shm_chat: $(BUILD_DIR)/shm_chat

$(BUILD_DIR)/shm_chat: shm_chat/shm_chat.c $(BUILD_DIR)/shm_ipc.o $(OBJS_COMMON) | $(BUILD_DIR)
	$(CC) $(CFLAGS) shm_chat/shm_chat.c $(BUILD_DIR)/shm_ipc.o $(OBJS_COMMON) -o $@ $(GUI_LDFLAGS)

clean:
	rm -rf $(BUILD_DIR)
