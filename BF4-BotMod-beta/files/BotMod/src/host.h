// Shared between the permanent loader (xinput9_1_0.dll) and the hot-reloadable core (BotModCore.dll) - BF4, x64.
// Anything that must survive a core reload lives in BotModHost. Bump BOTMOD_HOST_VERSION when the layout changes
// (a mismatched core refuses to start; restart the server in that case).
#pragma once
#include <stdint.h>

#define BOTMOD_HOST_VERSION 1001   // 1000+ = the BF4 (64-bit) line
#define MAX_BOTS 64

typedef struct BotModHost {
    int version;
    void (*log)(const char *fmt, ...);
    unsigned frame;            // incremented by the loader every ServerPlayerManager::update
    int gamePort;
    char *exeBase;             // bf4_server_Final.exe image base (addresses in the core are RVAs from it)
    void *playerManager;       // ServerPlayerManager* from the last update (rcx of the hooked call)
    float lastDt;              // (not filled yet)

    int botCount;
    void *bots[MAX_BOTS];      // ServerPlayer*
    void *botInput[MAX_BOTS];  // EntryInput* we own

    unsigned char reserved[4096];
} BotModHost;

// Core exports (undecorated).
typedef int (*BotModInit_t)(BotModHost *host);
typedef void (*BotModTick_t)(void);
typedef void (*BotModCommand_t)(char *line);
typedef void (*BotModShutdown_t)(void);
