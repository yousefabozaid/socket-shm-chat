# Two Chat Systems in C (Socket Chat & Shared-Memory Chat)

Two lightweight group chat systems written in C11 sharing an immediate-mode GUI powered by [raylib](https://www.raylib.com/) and [raygui](https://github.com/raysan5/raygui):
1. **Part A (Socket Chat):** Centralized TCP client-server chat running over IPv4.
2. **Part B (Shared-Memory Chat):** Serverless, peer-to-peer inter-process communication (IPC) on a single machine utilizing POSIX shared memory (`shm_open`, `mmap`) and named semaphores (`sem_open`).

> [!tip] Full documentation
> See [DOCUMENTATION.md](DOCUMENTATION.md) for detailed implementation notes, architecture diagrams, concurrency rules, and screenshots.

---

## Quick Start (Windows + Ubuntu WSL2)

Already have an Ubuntu WSL distro? From inside Ubuntu, in the project folder:

```bash
bash setup_wsl.sh     # installs deps, builds raylib if needed, compiles
./run.sh              # interactive menu: socket chat / shared-memory chat
```

`run.sh` shortcuts:

```bash
./run.sh socket        # TCP demo: server + 2 clients
./run.sh shm           # shared-memory demo: 2 clients
./run.sh reset         # clean up /dev/shm IPC objects
```

GUI windows use **WSLg** (built into Windows 11 and Windows 10 22H2+). If windows
do not appear, run in Administrator PowerShell: `wsl --update` then `wsl --shutdown`.
For the manual/team setup steps, see the sections below.

---

## 1. System Setup and Prerequisites

### Target Platforms
- **Void Linux (Team Leader):** Raylib is already installed in `/usr/local`. No need to rebuild raylib.
- **Ubuntu & WSL2 (Teammates):** Follow the step-by-step installation instructions below.

---

### Setup for Void Linux (Team Leader)
If any build tools are missing, install them via `xbps`:
```bash
sudo xbps-install -S base-devel pkg-config
```
Verify the installed raylib version:
```bash
pkg-config --modversion raylib || grep 'define RAYLIB_VERSION ' /usr/include/raylib.h /usr/local/include/raylib.h
```

---

### Setup for Ubuntu / WSL2 (Teammates)

#### Step 1: Install Build Tools and X11/OpenGL Libraries
```bash
sudo apt update
sudo apt install -y build-essential git pkg-config libasound2-dev libx11-dev \
  libxrandr-dev libxi-dev libgl1-mesa-dev libglu1-mesa-dev libxcursor-dev \
  libxinerama-dev libwayland-dev libxkbcommon-dev
```

#### Step 2: Build and Install Raylib
Run this outside of the project repository directory:
```bash
# Clone raylib (matching raygui v5.0 compatibility: branch 5.5 or master)
git clone --depth 1 --branch 5.5 https://github.com/raysan5/raylib.git
cd raylib/src
make PLATFORM=PLATFORM_DESKTOP
sudo make install
sudo ldconfig
```

#### Step 3: WSL2 GUI Requirement (WSLg)
If running under Windows Subsystem for Linux (WSL2), ensure WSLg is enabled so the raylib window can open:
1. In an Administrator Windows PowerShell, run:
   ```powershell
   wsl --update
   wsl --shutdown
   ```
2. Re-open Ubuntu. Verify version 2 via `wsl -l -v`.

---

## 2. Project Structure

```text
chat-project/
├── Makefile                    # Build rules for server, client, shm_chat
├── README.md                   # Setup guide and technical documentation
├── third_party/
│   ├── raygui.h                # raygui v5.0 header
│   └── raygui_impl.c           # Compiles RAYGUI_IMPLEMENTATION
├── common/
│   ├── chat_ui.h               # Shared ChatLog definitions and UI interface
│   └── chat_ui.c               # Raylib/Raygui UI event loop and line wrapper
├── socket_chat/
│   ├── net_common.h            # Networking limits, send_all() loop
│   ├── server.c                # Multi-threaded TCP broadcast server
│   └── client.c                # GUI TCP client with background receiver thread
└── shm_chat/
    ├── shm_ipc.h               # Shared memory struct and semaphore prototypes
    ├── shm_ipc.c               # shm_open, mmap, named semaphores implementation
    └── shm_chat.c              # Serverless GUI chat with background receiver thread
```

---

## 3. Building the Project

Run `make` to compile all executables into the `build/` directory:
```bash
make
```

### Build Targets:
- `make all`: Compiles `build/server`, `build/client`, and `build/shm_chat`.
- `make server`: Compiles only the console TCP server (does not link raylib).
- `make client`: Compiles the graphical TCP socket client.
- `make shm_chat`: Compiles the serverless shared-memory GUI chat.
- `make clean`: Removes the `build/` directory and object files.

---

## 4. Running Part A: TCP Socket Chat

### On a Single Machine (Localhost)

1. **Start the Console Server** (default port is `5000`):
   ```bash
   ./build/server 5000
   ```
2. **Launch Client Instances** (in separate terminal windows):
   ```bash
   ./build/client 127.0.0.1 Alice 5000
   ./build/client 127.0.0.1 Bob 5000
   ./build/client 127.0.0.1 Charlie 5000
   ```

### Across Two Physical Machines on a LAN

1. **Find Server IP Address:**
   On the host machine running the server, check the local IPv4 address:
   ```bash
   ip -4 addr
   ```
   (e.g., `192.168.1.50`). Ensure your firewall permits incoming TCP connections on port 5000 (`sudo ufw allow 5000/tcp` on Ubuntu).
2. **Start the Server:**
   ```bash
   ./build/server 5000
   ```
3. **Connect Clients from Both Machines:**
   ```bash
   ./build/client 192.168.1.50 Alice 5000
   ```

### If Server Runs Inside WSL2
WSL2 NAT networking can block incoming LAN connections. On Windows 11 (22H2 or newer):
1. Create or edit `%USERPROFILE%\.wslconfig`:
   ```ini
   [wsl2]
   networkingMode=mirrored
   ```
2. Run `wsl --shutdown` in PowerShell, then re-open Ubuntu.
3. Add a Windows firewall rule in Administrator PowerShell:
   ```powershell
   New-NetFirewallHyperVRule -Name "ChatServer" -DisplayName "Chat Server" -Direction Inbound -VMCreatorId '{40E0AC32-46A5-438A-A0B2-2B479E8F2E90}' -Protocol TCP -LocalPorts 5000
   ```

---

## 5. Running Part B: Shared-Memory Chat

Shared-memory chat runs completely serverless on a single host. All peer processes communicate directly through kernel-managed shared memory.

1. **Join the Chat Room:**
   Open multiple terminals and run:
   ```bash
   ./build/shm_chat Alice
   ./build/shm_chat Bob
   ./build/shm_chat Charlie
   ```
2. **Crash Recovery & Reset:**
   If a client was abruptly terminated (`kill -9`) while holding a lock or if you wish to clean up IPC objects after all windows are closed:
   ```bash
   ./build/shm_chat --reset
   ```
   This unlinks `/oschat_shm`, `/oschat_lock`, and all `/oschat_notify_0..9` semaphores.

---

## 6. Architecture & Concurrency Deep Dive

### Concurrency Model
Both clients maintain an identical thread separation:
- **Main Thread:** Exclusively drives the Raylib graphics window at 60 FPS, captures user input via Raygui, and executes rendering. No blocking I/O is allowed here.
- **Background Receiver Thread:**
  - In **Socket Chat**: Performs blocking reads on the TCP stream (`fgets`).
  - In **Shared-Memory Chat**: Sleeps on its assigned named semaphore (`sem_wait`), consuming zero CPU cycles while idle.

### Mutexes & Critical Sections
- **`ChatLog.lock` (pthread_mutex_t):** Protects the fixed-size message array and count. The UI thread locks it while drawing; receiver threads lock it while appending. Crucially, the lock is never held while calling `on_send()` to prevent deadlocks.
- **`g_clients_lock` (Server):** Protects the active socket array `g_clients[10]`. Ensures that adding, dropping, or broadcasting to sockets cannot conflict.

### Shared Memory & Semaphores
- **`/oschat_shm`:** A POSIX shared memory segment created with `shm_open` and mapped with `mmap(..., MAP_SHARED)`. Holds a 100-message circular ring buffer and a user PID table.
- **`/oschat_lock`:** A named binary semaphore (initial value `1`) providing mutual exclusion across all independent processes.
- **`/oschat_notify_0` through `_9`:** Named counting semaphores (initial value `0`). When a user writes a message, it increments `next_seq` and posts to the notify semaphores of all other active participants.
- **Zombie Process Detection:** When joining, processes inspect claimed slots using `kill(pid, 0)`. If this returns `ESRCH`, the slot belonged to a crashed process and is reclaimed automatically.

---

## 7. Known Specifications & Limits
- **Max Users:** 10 simultaneous users. An 11th client connection or join is politely refused.
- **Message Length:** 200 ASCII characters per message (`MAX_TEXT = 201`).
- **Ring Buffer Size:** 100 messages (`RING_SIZE = 100`). In the shared-memory system, writers overwrite the oldest messages rather than blocking; very slow readers will skip ahead to the oldest available message.
- **Scope:** ASCII group chat only (no private messaging, file transfers, or persistent chat logs).

---

## 8. Team Ownership & Responsibilities

| Student | Owns | Reviews |
|---|---|---|
| **Student 1** | Makefile, directory structure, setup, shared GUI module (Phases 1–2) | Socket client |
| **Student 2** | TCP console server & client connection management (Phase 3) | Shared-memory IPC |
| **Student 3** | TCP client implementation & network tests (Phases 4–5) | TCP server |
| **Student 4** | Shared-memory IPC (`shm_ipc.c`, ring buffer & semaphores) (Phase 6) | Shared GUI |
| **Student 5** | `shm_chat` main & receiver, crash robustness, README (Phases 6–8) | Setup and test suite |
