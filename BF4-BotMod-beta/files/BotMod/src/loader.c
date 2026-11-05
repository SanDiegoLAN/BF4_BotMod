// BF4 BotMod loader (x64) - loaded by bf4_server_Final.exe as a proxy xinput9_1_0.dll (real exports forwarded to
// xinput9_1_0_orig.dll, see loader.def). Owns the per-frame hook, the command file and persistent bot state, and
// hot-loads the bot logic from BotModCore.dll so it can be rebuilt without restarting the server ("reload").
// Ported from the BF3 (32-bit) loader: same console / command-file / log behaviour.
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "host.h"

#define RVA_PM_UPDATE 0x00bd8710   // fb::ServerPlayerManager::update(this, float dt) - every server frame, main thread
// push rbx; push rbp; push rsi; push rdi; push r12; push r14; push r15; sub rsp,0x80  (18 bytes, position-independent)
static const unsigned char kUpdatePrologue[18] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57,
                                                  0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00};

static BotModHost g_host;
static FILE *g_log;
static char g_dir[MAX_PATH];
static char g_cmdPath[MAX_PATH];
static CRITICAL_SECTION g_queueLock;
static char g_queue[32][128];
static int g_queueCount;

static HMODULE g_core;
static unsigned g_coreGeneration;
static BotModTick_t g_coreTick;
static BotModCommand_t g_coreCommand;
static BotModShutdown_t g_coreShutdown;

#define LOG_ROTATE_BYTES (50L * 1024 * 1024)
static char g_logPath[MAX_PATH + 32];
static CRITICAL_SECTION g_logLock;
static void rotate_log_locked(void)
{
    char old[MAX_PATH + 48];
    snprintf(old, sizeof old, "%.*s.old.log", (int)(strlen(g_logPath) - 4), g_logPath);
    if (g_log) fclose(g_log);
    MoveFileExA(g_logPath, old, MOVEFILE_REPLACE_EXISTING);
    g_log = fopen(g_logPath, "a");
}

// Console echo through a writer thread (a selection in the console window must never freeze the game thread).
#define CON_LINES 512
static char g_con[CON_LINES][1100];
static unsigned g_conHead, g_conTail, g_conDropped;
static CRITICAL_SECTION g_conLock;
static HANDLE g_conEvent, g_conOut;
static void console_push(const char *s)
{
    EnterCriticalSection(&g_conLock);
    if (g_conHead - g_conTail < CON_LINES) snprintf(g_con[g_conHead++ % CON_LINES], sizeof g_con[0], "[BotMod] %s\r\n", s);
    else g_conDropped++;
    LeaveCriticalSection(&g_conLock);
    if (g_conEvent) SetEvent(g_conEvent);
}
static DWORD WINAPI console_writer(LPVOID unused)
{
    (void)unused;
    for (;;) {
        WaitForSingleObject(g_conEvent, 1000);
        for (;;) {
            char line[1100];
            unsigned dropped;
            EnterCriticalSection(&g_conLock);
            int have = g_conTail != g_conHead;
            if (have) memcpy(line, g_con[g_conTail++ % CON_LINES], sizeof line);
            dropped = g_conDropped; g_conDropped = 0;
            LeaveCriticalSection(&g_conLock);
            DWORD w;
            if (dropped) {
                char note[80];
                int n = snprintf(note, sizeof note, "[BotMod] (%u line(s) not shown here - see the log file)\r\n", dropped);
                WriteConsoleA(g_conOut, note, n, &w, NULL);
            }
            if (!have) break;
            WriteConsoleA(g_conOut, line, (DWORD)strlen(line), &w, NULL);
        }
    }
    return 0;
}

static void host_log(const char *fmt, ...)
{
    va_list ap;
    char buf[1024];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    console_push(buf);
    EnterCriticalSection(&g_logLock);
    if (g_log) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_log, "%02d:%02d:%02d %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        fflush(g_log);
        if (ftell(g_log) > LOG_ROTATE_BYTES) rotate_log_locked();
    }
    LeaveCriticalSection(&g_logLock);
}

static void unload_core(void)
{
    if (!g_core) return;
    if (g_coreShutdown) g_coreShutdown();
    FreeLibrary(g_core);
    g_core = NULL;
    g_coreTick = NULL;
    g_coreCommand = NULL;
    g_coreShutdown = NULL;
}

// Copies BotModCore.dll to a per-generation name before loading so the build output never stays locked.
static void load_core(void)
{
    char src[MAX_PATH], dst[MAX_PATH];
    snprintf(src, sizeof src, "%s\\BotModCore.dll", g_dir);
    if (GetFileAttributesA(src) == INVALID_FILE_ATTRIBUTES) { host_log("core: %s not found", src); return; }

    unload_core();
    g_coreGeneration++;
    snprintf(dst, sizeof dst, "%s\\BotModCore.loaded%u_%d.dll", g_dir, g_coreGeneration % 2, g_host.gamePort);
    if (!CopyFileA(src, dst, FALSE)) { host_log("core: copy to %s failed (%lu)", dst, GetLastError()); return; }

    HMODULE m = LoadLibraryA(dst);
    if (!m) { host_log("core: LoadLibrary failed (%lu)", GetLastError()); return; }
    BotModInit_t init = (BotModInit_t)GetProcAddress(m, "botmod_init");
    BotModTick_t tick = (BotModTick_t)GetProcAddress(m, "botmod_tick");
    BotModCommand_t cmd = (BotModCommand_t)GetProcAddress(m, "botmod_command");
    BotModShutdown_t shut = (BotModShutdown_t)GetProcAddress(m, "botmod_shutdown");
    if (!init || !tick || !cmd || !shut) { host_log("core: missing exports"); FreeLibrary(m); return; }
    if (!init(&g_host)) { host_log("core: init failed"); FreeLibrary(m); return; }
    g_core = m;
    g_coreTick = tick;
    g_coreCommand = cmd;
    g_coreShutdown = shut;
    host_log("core: loaded generation %u", g_coreGeneration);
}

static void run_command(char *line)
{
    char *nl = strpbrk(line, "\r\n");
    if (nl) *nl = 0;
    while (*line == ' ') line++;
    if (!*line) return;
    if (!strcmp(line, "reload")) { host_log("> reload"); load_core(); return; }
    if (!strcmp(line, "unload")) { host_log("> unload"); unload_core(); return; }
    if (g_coreCommand) g_coreCommand(line);
    else host_log("no core loaded; command ignored: %s", line);
}

static void poll_command_file(void)
{
    FILE *f = fopen(g_cmdPath, "r");
    if (!f) return;
    char lines[32][128];
    int n = 0;
    while (n < 32 && fgets(lines[n], sizeof lines[n], f)) n++;
    fclose(f);
    DeleteFileA(g_cmdPath);
    for (int i = 0; i < n; i++) run_command(lines[i]);
}

// Called on the server main thread at the start of every ServerPlayerManager::update.
void loader_tick(void *pm)
{
    g_host.playerManager = pm;
    g_host.frame++;

    EnterCriticalSection(&g_queueLock);
    int n = g_queueCount;
    char local[32][128];
    memcpy(local, g_queue, sizeof(g_queue[0]) * n);
    g_queueCount = 0;
    LeaveCriticalSection(&g_queueLock);
    for (int i = 0; i < n; i++) run_command(local[i]);

    static int s_triedInitialLoad;
    if (!s_triedInitialLoad) { s_triedInitialLoad = 1; host_log("first ServerPlayerManager::update (pm=%p)", pm); load_core(); }
    if (g_coreTick) g_coreTick();
    if (g_host.frame % 30 == 0) poll_command_file();
}

// Entry thunk: keeps every argument register (rcx, rdx, r8, r9, xmm0-3) for the original, calls loader_tick(rcx),
// then jumps to the trampoline (the 18 stolen prologue bytes + a jump back into the function).
void *g_pmUpdateTrampoline;
extern void hook_pm_update(void);
__asm__(
    ".intel_syntax noprefix\n"
    ".globl hook_pm_update\n"
    "hook_pm_update:\n"
    "  push rcx\n"
    "  push rdx\n"
    "  push r8\n"
    "  push r9\n"
    "  push rax\n"                       // 5 pushes: rsp is 16-aligned again (entry was 8 mod 16)
    "  sub rsp, 0x60\n"                  // 0x20 shadow space + 4 xmm saves
    "  movdqu [rsp + 0x20], xmm0\n"
    "  movdqu [rsp + 0x30], xmm1\n"
    "  movdqu [rsp + 0x40], xmm2\n"
    "  movdqu [rsp + 0x50], xmm3\n"
    "  call loader_tick\n"
    "  movdqu xmm0, [rsp + 0x20]\n"
    "  movdqu xmm1, [rsp + 0x30]\n"
    "  movdqu xmm2, [rsp + 0x40]\n"
    "  movdqu xmm3, [rsp + 0x50]\n"
    "  add rsp, 0x60\n"
    "  pop rax\n"
    "  pop r9\n"
    "  pop r8\n"
    "  pop rdx\n"
    "  pop rcx\n"
    "  jmp qword ptr [rip + g_pmUpdateTrampoline]\n"
    ".att_syntax prefix\n");

static void write_abs_jmp(unsigned char *at, void *to)
{
    at[0] = 0xFF; at[1] = 0x25; *(uint32_t *)(at + 2) = 0;   // jmp qword ptr [rip+0]
    *(uint64_t *)(at + 6) = (uint64_t)to;
}

static int install_update_hook(void)
{
    unsigned char *target = (unsigned char *)g_host.exeBase + RVA_PM_UPDATE;
    if (memcmp(target, kUpdatePrologue, sizeof kUpdatePrologue) != 0) {
        host_log("ERROR: ServerPlayerManager::update prologue mismatch - wrong server build? BotMod disabled.");
        return 0;
    }
    unsigned char *tr = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) { host_log("ERROR: no trampoline memory"); return 0; }
    memcpy(tr, kUpdatePrologue, sizeof kUpdatePrologue);
    write_abs_jmp(tr + sizeof kUpdatePrologue, target + sizeof kUpdatePrologue);
    g_pmUpdateTrampoline = tr;

    DWORD old;
    VirtualProtect(target, sizeof kUpdatePrologue, PAGE_EXECUTE_READWRITE, &old);
    write_abs_jmp(target, (void *)hook_pm_update);
    memset(target + 14, 0x90, sizeof kUpdatePrologue - 14);
    VirtualProtect(target, sizeof kUpdatePrologue, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof kUpdatePrologue);
    host_log("hooked ServerPlayerManager::update @ %p", target);
    return 1;
}

static DWORD WINAPI console_thread(LPVOID unused)
{
    (void)unused;
    char line[128];
    while (fgets(line, sizeof line, stdin)) {
        EnterCriticalSection(&g_queueLock);
        if (g_queueCount < 32) strcpy(g_queue[g_queueCount++], line);
        LeaveCriticalSection(&g_queueLock);
    }
    return 0;
}

static int parse_game_port(void)
{
    const char *p = strstr(GetCommandLineA(), "-GamePort ");
    return p ? atoi(p + 10) : 0;
}

static int is_bf4_final_server(void)
{
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    const char *base = strrchr(exe, '\\');
    base = base ? base + 1 : exe;
    return _stricmp(base, "bf4_server_Final.exe") == 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(inst);
    if (!is_bf4_final_server()) return TRUE;

    InitializeCriticalSection(&g_queueLock);
    InitializeCriticalSection(&g_conLock);
    g_host.version = BOTMOD_HOST_VERSION;
    g_host.log = host_log;
    g_host.gamePort = parse_game_port();
    g_host.exeBase = (char *)GetModuleHandleA(NULL);

    GetModuleFileNameA(NULL, g_dir, sizeof g_dir);
    *strrchr(g_dir, '\\') = 0;
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%s\\BotMod_%d.log", g_dir, g_host.gamePort);
    InitializeCriticalSection(&g_logLock);
    snprintf(g_logPath, sizeof g_logPath, "%s", path);
    g_log = fopen(path, "a");
    if (g_log) { fseek(g_log, 0, SEEK_END); if (ftell(g_log) > LOG_ROTATE_BYTES) rotate_log_locked(); }
    snprintf(g_cmdPath, sizeof g_cmdPath, "%s\\BotMod_%d.cmd", g_dir, g_host.gamePort);

    if (AllocConsole()) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONIN$", "r", stdin);
        char title[64];
        snprintf(title, sizeof title, "Battl3Bots BF4 - port %d", g_host.gamePort);
        SetConsoleTitleA(title);
        HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode;
        if (GetConsoleMode(in, &mode)) SetConsoleMode(in, (mode | ENABLE_EXTENDED_FLAGS) & ~ENABLE_QUICK_EDIT_MODE);
        g_conOut = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (g_conOut != INVALID_HANDLE_VALUE) {
            g_conEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
            CloseHandle(CreateThread(NULL, 0, console_writer, NULL, 0, NULL));
        }
    }
    host_log("loader started (BF4 x64, port %d, exe %p). Commands via console or %s ('reload' hot-swaps BotModCore.dll)",
             g_host.gamePort, g_host.exeBase, g_cmdPath);

    if (install_update_hook())
        CloseHandle(CreateThread(NULL, 0, console_thread, NULL, 0, NULL));
    return TRUE;
}
