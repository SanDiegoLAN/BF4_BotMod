// BF4 BotMod core (x64, hot-reloadable BotModCore.dll). Port in progress from the BF3 core (src_bf3\core.c).
// Addresses are RVAs from bf4_server_Final.exe (image base 0x140000000, build WarsawY205ServerPc ts 1525918474).
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include "host.h"
#include "nav.h"
#include "chat.h"
static int g_perf;   // (perf counters - see botmod_tick)
static double g_perfSum[24], g_perfMax[24], g_perfFreq;
static unsigned g_perfN;

static BotModHost *H;
#define bot_log(...) H->log(__VA_ARGS__)
#define EXE(rva) ((void *)(H->exeBase + (rva)))
#define CORE_GEN 303

// ---- Reverse-engineered addresses (RVA) / offsets ----
#define RVA_PM_CREATE_PLAYER   0x00bc8d00  // ServerPlayer* ServerPlayerManager::createPlayer(pm, u8 local, eastl::string *name, int id, bool spectator)
#define RVA_PLAYER_VTABLE      0x01fd62b0  // ServerPlayer vtable (set by the ctor at 0x140bc3250)
#define OFF_PM_PLAYERS         0x270       // eastl::vector<ServerPlayer*> begin/end (spectators separate at +0x4a8)
#define OFF_PM_SPECTATORS      0x4a8
#define OFF_PM_MAX_PLAYERS     0x10
#define OFF_PM_BY_ID           0x928       // ServerPlayer*[id]
#define OFF_PLAYER_NAME        0x18        // eastl::string (begin, end, cap)
#define OFF_PLAYER_SPECTATOR   0x13c9
#define OFF_PLAYER_ONLINE_ID   0x38        // u64 key of the account (RCON guid lookup)
#define OFF_PLAYER_ONLINE_NAME 0x40        // char[0x18] - the name RCON / the scoreboard show
#define OFF_PLAYER_TEAM        0x13cc
#define RVA_ADD_TO_TEAM        0x00249f10  // bool addToTeam(TeamMgr*, ServerPlayer*, int team, bool, bool) - as admin.movePlayer: (.., 1, 1)
#define RVA_SET_SQUAD          0x00249970  // bool setSquad(TeamMgr*, ServerPlayer*, int squad, bool)
#define RVA_TEAM_MGR           0x0266cfa0  // the TeamMgr object admin.movePlayer passes
#define RVA_GAME_CONTEXT       0x02c68148  // ServerGameContext* global (+0x8 message manager, +0x60 ServerPlayerManager)

#define RVA_EXT_OFFSET         0x025e3ff8  // u32: VeniceServerPlayerExtent offset inside ServerPlayer
#define RVA_EXT_REQUEST_SPAWN  0x0025fb10  // bool Ext::requestSpawn(ext, bool) - what NetworkSpawnMessage ends in
#define RVA_EXT_SELECT_SPAWN   0x0025e220  // bool Ext::selectSpawn(ext, spawnEntity) (entity = weak ref target - 0x38)
#define RVA_PLAYER_SET_BLUEPRINT 0x00bd7570 // ServerPlayer::setSelectedSoldierBlueprint(pl, bp) - refcounted at +0x1560
#define OFF_PLAYER_BLUEPRINT   0x1560
#define OFF_PLAYER_SPAWN_TIMER 0x1580      // float; spawning is refused while > 0
#define OFF_PLAYER_CONTROLLED  0x14a8      // non-zero once the player has a soldier (spawn requests are ignored then)
#define OFF_EXT_SPAWN_REF      0x40        // weak ref to the selected spawn point ([ref] - 8 = entity)
#define RVA_AUTO_SPAWN_FLAG    0x02671340  // ptr to a byte: if set, a player with no valid spawn point gets a default one
typedef unsigned char (*ExtBool_t)(void *ext, unsigned char b);
typedef unsigned char (*ExtPtr_t)(void *ext, void *p);
typedef void (*PlayerPtr_t)(void *pl, void *p);
typedef unsigned char (*AddToTeam_t)(void *mgr, void *pl, int team, unsigned char a, unsigned char b);
typedef unsigned char (*SetSquad_t)(void *mgr, void *pl, int squad, unsigned char a);
typedef void *(*PmCreatePlayer_t)(void *pm, unsigned char local, void *nameStr, int id, unsigned char spectator);

// ---- Safe memory access (the core must never fault the server while probing) ----
static int safe_read(const void *addr, void *out, size_t n)
{
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), addr, out, n, &got) && got == n;
}
static uint64_t rd64(const void *a) { uint64_t v = 0; safe_read(a, &v, 8); return v; }
static uint32_t rd32(const void *a) { uint32_t v = 0; safe_read(a, &v, 4); return v; }

static const char *player_name(char *pl, char *buf, int n)
{
    char *s = (char *)rd64(pl + OFF_PLAYER_NAME);
    buf[0] = 0;
    if (s && safe_read(s, buf, n - 1)) buf[n - 1] = 0;
    else snprintf(buf, n, "?");
    return buf;
}

#define RVA_MSG_PLAYER_CREATE_CTOR 0x01c5aad0  // ServerPlayerCreateMessage ctor (+0x28 player)
#define RVA_MSG_BASE_DTOR          0x007125b0
#define RVA_MM_DISPATCH            0x00715920  // dispatch(&ctx->messageManager (ctx+8), msg)
#define RVA_PLAYER_LEVEL_LOADED    0x00bd0770  // ServerPlayer::onLevelLoaded: +0x1584 = 1, sends ServerPlayerLevelLoadedMessage
typedef void (*ThisVoid_t)(void *o);
typedef void (*Dispatch_t)(void *mm, void *msg);
// What a human join sends after createPlayer (ServerConnection::onCreatePlayerMessage), minus the per-connection message.
static void player_join_messages(char *pl)
{
    char *ctx = (char *)rd64(EXE(RVA_GAME_CONTEXT));
    unsigned char msg[0x80] __attribute__((aligned(16))) = {0};
    ((ThisVoid_t)EXE(RVA_MSG_PLAYER_CREATE_CTOR))(msg);
    *(void **)(msg + 0x28) = pl;
    ((Dispatch_t)EXE(RVA_MM_DISPATCH))(ctx + 8, msg);
    ((ThisVoid_t)EXE(RVA_MSG_BASE_DTOR))(msg);
    ((ThisVoid_t)EXE(RVA_PLAYER_LEVEL_LOADED))(pl);
}

#define OFF_PLAYER_INPUT           0x14a0      // EntryInputRawExtent* - a human's comes from its connection (+0x24e8)
#define RVA_INPUT_EXTENT_CTOR      0x00b6e060  // EntryInputRawExtent ctor (vtable 0x1fc3938)
#define INPUT_EXTENT_ALLOC         0x1000      // (the type's real size is smaller; zeroed, never freed - like BF3)
// A bot's own input block (the engine reads its soldier's controls from here).
static int bot_index(void *pl);
static int g_step;   // 0 off, 1 on (bot soldiers single-stepped each frame)
static void *bot_make_input(char *pl)
{
    if (rd64(pl + OFF_PLAYER_INPUT)) return (void *)rd64(pl + OFF_PLAYER_INPUT);
    void *in = _aligned_malloc(INPUT_EXTENT_ALLOC, 16);
    memset(in, 0, INPUT_EXTENT_ALLOC);
    ((ThisVoid_t)EXE(RVA_INPUT_EXTENT_CTOR))(in);
    *(void **)(pl + OFF_PLAYER_INPUT) = in;
    int i = bot_index(pl);
    if (i >= 0) H->botInput[i] = in;
    return in;
}

static int player_team(char *pl) { return (int)rd32(pl + OFF_PLAYER_TEAM); }

static void *player_manager(void) { return H->playerManager; }

// Every player (humans, bots, spectators) - into out[], returns the count.
// Per-frame caches (2026-11-04 22:15: every read is a ReadProcessMemory call - all_players() alone was ~68 of them, called many times
// a tick): the player list and vehicle transforms are read once a frame. Only on the game thread (probes run on other threads too).
static DWORD g_mainTid;
static int all_players_raw(char **out, int max);
static int all_players(char **out, int max)
{
    static unsigned at = 0xffffffffu; static char *cache[256]; static int cn;
    if (!g_mainTid || GetCurrentThreadId() != g_mainTid) return all_players_raw(out, max);
    if (at != H->frame) { at = H->frame; cn = all_players_raw(cache, 256); }
    int n = cn < max ? cn : max;
    memcpy(out, cache, (size_t)n * sizeof(char *));
    return n;
}
static int all_players_raw(char **out, int max)
{
    char *pm = player_manager();
    int n = 0;
    if (!pm) return 0;
    const int lists[2] = {OFF_PM_PLAYERS, OFF_PM_SPECTATORS};
    for (int l = 0; l < 2; l++) {
        char **b = (char **)rd64(pm + lists[l]), **e = (char **)rd64(pm + lists[l] + 8);
        if (!b || e < b || e - b > 256) continue;
        for (char **p = b; p < e && n < max; p++) { char *pl = (char *)rd64(p); if (pl) out[n++] = pl; }
    }
    return n;
}

// The engine type name of an object (x64 Frostbite: vtable slot 0 = getType: lea rax, [TypeInfo]; ret; TypeInfo +0 -> data +0 -> name)
static int g_dmgTypes;
static void damage_seen(char *victimSoldier, char *attacker, float dmg);
static int type_name(void *obj, char *out, int n)
{
    uint64_t vt = rd64(obj);
    if (vt < (uint64_t)H->exeBase || vt >= (uint64_t)H->exeBase + 0x3500000) return 0;
    unsigned char code[8]; uint64_t f = rd64((void *)vt);
    if (!f || !safe_read((void *)f, code, 8) || code[0] != 0x48 || code[1] != 0x8d || code[2] != 0x05 || code[7] != 0xc3) { snprintf(out, n, "vt+%llx", (unsigned long long)(vt - (uint64_t)H->exeBase)); return 1; }
    int32_t rel; memcpy(&rel, code + 3, 4);
    uint64_t ti = f + 7 + rel, dat = rd64((void *)ti), np = dat ? rd64((void *)dat) : 0;
    char nm[64] = "";
    if (!np || !safe_read((void *)np, nm, 63)) return 0;
    nm[63] = 0; snprintf(out, n, "%s", nm);
    return 1;
}
// Spotting (2026-11-05, with the user): a human's Q reaches the server as VeniceNetworkSpottingMessage (vt +0x1d79440): +0x48 = the
// spotter (player +0x13d0, tag 2), +0x58 = the target (soldier +0x80, tag 2), +0x68 / +0x78 = 2; the server hands it to every
// ServerSpottingTargetComponent (vt +0x1d8e920) through 0x2a0130(component, msg). A bot's spot: a copy of the last real message with
// the spotter / target replaced, to the target soldier's own component.
static unsigned char g_spotTpl[0x100]; static int g_spotHave, g_spotLog; static char *g_spotOwn; static char *g_spotComp[256]; static int g_spotCompN;
static int bot_index(void *pl)
{
    for (int i = 0; i < H->botCount; i++) if (H->bots[i] == pl) return i;
    return -1;
}
static int is_bot_player(uint64_t pl) { return bot_index((void *)pl) >= 0; }

// ---- Probe hooks (live reverse engineering): log calls + argument registers of candidate engine functions ----
// Each entry steals whole instructions (>= 14 bytes, no rip-relative / branches - checked offline with capstone).
typedef struct ProbeDef { uint32_t rva; int steal; const char *bytes; const char *name; } ProbeDef;
static const ProbeDef kProbes[] = {
    {0x00237f80, 16, "\x48\x8b\xc4\x55\x41\x54\x41\x55\x41\x56\x41\x57\x48\x8d\x68\xa1", "SpawnMgr::onMessage"},
    {0x0023bc80, 15, "\x48\x89\x5c\x24\x08\x48\x89\x6c\x24\x10\x48\x89\x74\x24\x18", "SpawnMgr::spawn"},
    {0x0023be10, 19, "\x40\x55\x56\x57\x41\x54\x41\x55\x41\x56\x41\x57\x48\x81\xec\xe0\x01\x00\x00", "SpawnMgr::squadSpawn"},
    {0x0025e220, 15, "\x40\x57\x48\x83\xec\x60\x48\xc7\x44\x24\x20\xfe\xff\xff\xff", "Ext::selectSpawn"},
    {0x0025fb10, 15, "\x40\x57\x48\x83\xec\x60\x48\xc7\x44\x24\x20\xfe\xff\xff\xff", "Ext::requestSpawn"},
    {0x00bd7570, 20, "\x48\x89\x5c\x24\x08\x57\x48\x83\xec\x20\x48\x8b\xf9\x48\x8b\x89\x60\x15\x00\x00", "Player::setBlueprint"},
    {0x0025e0b0, 15, "\x40\x57\x48\x83\xec\x30\x48\xc7\x44\x24\x20\xfe\xff\xff\xff", "Ext::setSpawnOnPlayer"},
    {0x0025e2b0, 15, "\x40\x57\x48\x83\xec\x30\x48\xc7\x44\x24\x20\xfe\xff\xff\xff", "Ext::setSpawnVehicle"},
    {0x00c4ab80, 20, "\x48\x8b\xc4\x57\x48\x81\xec\x40\x02\x00\x00\x48\xc7\x44\x24\x38\xfe\xff\xff\xff", "CSE::spawnControllable"},
    {0x00c4ade0, 20, "\x40\x55\x56\x57\x41\x54\x41\x55\x41\x56\x41\x57\x48\x8d\xac\x24\x80\xfc\xff\xff", "SpawnEntity::spawnControllable"},
    {0x00c41ca0, 21, "\x40\x55\x53\x56\x57\x41\x54\x41\x55\x41\x56\x41\x57\x48\x8d\xac\x24\xd8\xfd\xff\xff", "CSE::initControllable"},
    {0x002638b0, 14, "\x48\x8b\xc4\x56\x57\x41\x56\x48\x81\xec\x90\x00\x00\x00", "PseudoMgr::update"},
    {0x00bd9210, 18, "\x40\x57\x48\x83\xec\x30\x48\x8b\x91\xa0\x14\x00\x00\x0f\x29\x74\x24\x20", "Player::setInputDt"},
    {0x0023d160, 18, "\x48\x8b\xc4\x55\x57\x41\x54\x41\x56\x41\x57\x48\x8d\xa8\xf8\xfa\xff\xff", "CapturePoint::update"},
    {0x00258a10, 16, "\x48\x8b\xc4\x57\x41\x54\x41\x55\x41\x56\x41\x57\x48\x83\xec\x50", "Venice::onOrder"},
    {0x00b5aba0, 18, "\x48\x8b\xc4\x56\x57\x41\x54\x41\x56\x41\x57\x48\x81\xec\x90\x00\x00\x00", "WeaponFiring::update"},
    {0x0029f290, 15, "\x48\x8b\xc4\x55\x41\x56\x41\x57\x48\x8b\xec\x48\x83\xec\x60", "Venice::onOrderMsg"},
    {0x0029ea10, 19, "\x48\x8b\xc4\x55\x48\x8b\xec\x48\x83\xec\x60\x48\xc7\x45\xc0\xfe\xff\xff\xff", "Venice::orderVoice"},
    {0x00255f90, 18, "\x48\x8b\xc4\x48\x89\x50\x10\x55\x56\x57\x41\x54\x41\x55\x41\x56\x41\x57", "Soldier::onDamage"},
    {0x002a0130, 20, "\x48\x89\x5c\x24\x18\x55\x56\x57\x48\x8d\x6c\x24\xb9\x48\x81\xec\x90\x00\x00\x00", "Spot::onMessage"},
    {0x011875b0, 16, "\x48\x89\x5c\x24\x08\x57\x48\x83\xec\x20\x8b\x42\x0c\x48\x8b\xda", "Player::onKitMessage"},
};
#define PROBE_KIT_MSG (NPROBES - 1)   // the kit message probe (last entry) mirrors humans' kit messages to bots
#define RVA_KIT_COMP_OFFSET  0x02610c60   // u32: the ServerPlayer component that takes the kit messages
#define MSG_SELECTED_WEAPON  0x0d246688   // NetworkPlayerSelectedWeaponMessage (one per kit slot)
#define MSG_SELECTED_UNLOCKS 0xf7531939   // NetworkPlayerSelectedUnlockAssetsMessage (appearance, unlocks)
typedef void (*KitMsg_t)(void *comp, void *msg);
static int g_kitMirror = 1;
static void *g_pseudoMgr;   // fb::PseudoPlayerManager (rcx of its update 0x2638b0)
// Commo rose (Q) orders = VeniceNetworkOrderMessage +0x60 (mapped live with the user 2026-11-04 13:16; "attack/defend" does
// not come through this message - a spot / objective marker?)
enum { ORD_NEED_MEDIC = 1, ORD_NEED_AMMO = 3, ORD_NEED_REPAIR = 6, ORD_NEED_RIDE = 7, ORD_GO_GO_GO = 8, ORD_NEGATIVE = 10,
       ORD_SORRY = 11, ORD_THANKS = 12, ORD_AFFIRMATIVE = 13, ORD_GET_IN = 15, ORD_GET_OUT = 16 };
typedef struct OrderEv { char *from, *to; unsigned type; } OrderEv;
static OrderEv g_ord[8]; static int g_ordN;   // orders a human gave a bot (from the probe), handled in the tick
static const char *order_name(unsigned t)
{
    switch (t) { case 1: return "need medic"; case 3: return "need ammo"; case 6: return "need repairs"; case 7: return "need a ride";
                 case 8: return "go go go"; case 10: return "negative"; case 11: return "sorry"; case 12: return "thank you";
                 case 13: return "affirmative"; case 15: return "get in"; case 16: return "get out"; }
    return "?";
}
static char *g_flag[32]; static int g_flagN;
// Radio (the commo-rose voice / icon): every VeniceNetworkOrderMessage goes to ~54 receiver objects (vt +0x1d8e920); the
// handler 0x29f290 calls 0x2a3380(receiver, sender player, type) on each - it keeps the sender (+0x90) and type (+0x80) and
// marks it for replication (0xcc0910(+0x30, 2)); clients play / show it. A bot "says" an order the same way.
#define VT_RADIO_RECEIVER 0x01d8e920
#define RVA_RADIO_SET     0x002a3380
static char *g_radio[256]; static int g_radioN;
// The VOICE (BF3's radio: an order event fired on the speaker's own component): the order handler 0x29ea10 runs on the
// sender's voice object (vt +0x1d90790 = [soldier +0xa20], its entity +0xb8 = the player) and per type builds
// 0xbb1430(event, target player | NULL, sender player, hash) and fires it 0x978270(object, event); the event's two refs
// (+0x28, +0x30) are released with 0x769430(ref, &slot). Hashes = the handler's jump table (types 8-16 = BF3's table).
#define VT_VOICE_OBJ 0x01d90790
static const uint32_t kOrderHash[26] = {0, 0x41bbbfb5, 0xe64bb6e0, 0x41b81a9b, 0x29903d93, 0xb651067d, 0x6353f5a8, 0x41adc10f,
    0x5d391f0c, 0x7f84e01d, 0x44daab47, 0xfc7719a1, 0x8e0b907f, 0x87757e00, 0x3f13e920, 0xfb0c89f5, 0x5c9dbedc, 0,
    0x69415ac9, 0x829c916b, 0x361b04e6, 0x707ec84d, 0x0139748a, 0x6566008a, 0xf8f0cc9c, 0x01424b19};
static void *player_soldier(void *pl);
static int bot_say_to(int i, unsigned type, char *to)
{
    char *so = i >= 0 && i < H->botCount ? player_soldier(H->bots[i]) : NULL, *obj = so ? (char *)rd64(so + 0xa20) : NULL;
    if (!obj || rd64(obj) != (uint64_t)EXE(VT_VOICE_OBJ) || type >= 26 || !kOrderHash[type]) return 0;
    uint64_t ev[32];
    memset(ev, 0, sizeof ev);
    ((void (*)(void *, void *, void *, uint32_t))EXE(0x00bb1430))(ev, to, H->bots[i], kOrderHash[type]);
    ((void (*)(void *, void *))EXE(0x00978270))(obj, ev);
    for (int k = 6; k >= 5; k--) if (ev[k]) ((void (*)(void *, void *))EXE(0x00769430))((void *)ev[k], &ev[k]);   // (+0x30, +0x28)
    return 1;
}
static int bot_say(int i, unsigned type) { return bot_say_to(i, type, NULL); }
// Said a little later (BF3 bot_say_later: a reply comes ~1 s after the call it answers)
#define SAY_DELAY_FRAMES 60
static struct { int bot; unsigned type, at; char *to; } g_sayQ[32];
static void bot_say_later_to(int i, unsigned type, unsigned delay, char *to)
{
    for (int k = 0; k < 32; k++) if (!g_sayQ[k].at) { g_sayQ[k].bot = i; g_sayQ[k].type = type; g_sayQ[k].at = H->frame + delay; g_sayQ[k].to = to; return; }
}
static void bot_say_later(int i, unsigned type, unsigned delay) { bot_say_later_to(i, type, delay, NULL); }
static void say_tick(void)
{
    for (int k = 0; k < 32; k++)
        if (g_sayQ[k].at && H->frame >= g_sayQ[k].at) { if (g_sayQ[k].bot < H->botCount) bot_say_to(g_sayQ[k].bot, g_sayQ[k].type, g_sayQ[k].to); g_sayQ[k].at = 0; }
}
typedef void (*RadioSet_t)(void *recv, void *sender, unsigned type);
static char *g_wf[256]; static int g_wfN;   // WeaponFiring objects seen updating (research: the ammo counters)
static unsigned g_wfAt[256];                 // frame each was last updated (the weapon in hand updates every frame)
// AMMO (found 2026-11-04): WeaponFiring +0x1a0 = rounds in the magazine (AK-12 31 -> 25 after 6 shots), +0x1a4 = reserve;
// WeaponFiring +0x1f0 = its weapon, weapon +0x708 = the owning ServerPlayer.
#define OFF_WF_MAG     0x1a0
#define OFF_WF_RESERVE 0x1a4
#define OFF_WF_WEAPON  0x1f0
#define OFF_WEAPON_PLAYER 0x708
static unsigned char g_wfSnap[256][0x400];   // ServerCapturePointEntity objects seen by the update probe (this level)
// Extra inputs BotMod adds to a bot's input state after the PseudoPlayer code built it (it rebuilds it every frame):
// set from the Player::setInputDt probe, which runs between that copy and the soldier's single step.
#define RVA_INPUT_SET_LEVEL 0x00b48e40   // EntryInputState::setLevel(state, u32 hash, float) - hash map [0x2bce8d8]
typedef void (*SetLevel_t)(void *state, uint32_t hash, float v);
typedef struct BotInject { uint32_t hash[4]; float val[4]; int n; } BotInject;
static BotInject g_inject[MAX_BOTS];
static int bot_index(void *pl);
static float g_pitchCmd[MAX_BOTS];   // pitch input to add this frame (set by aim_tick)
static int g_pitchCmdOn[MAX_BOTS];
// "inwatch <player|off>": log every input of that (human) player whose level changes (research: which hash a key is)
static unsigned g_pressHash[64], g_pressUntil[64];   // ("press": a tapped input per bot)
static char *g_inWatch; static uint32_t g_iwHash[512]; static float g_iwPrev[512]; static int g_iwN;
typedef float (*GetLevel_t)(void *state, uint32_t hash);
static void inwatch_tick(char *pl)
{
    void *st = (void *)rd64(pl + 0x14a0);
    if (!st) return;
    if (!g_iwN) {
        char *m = (char *)rd64(EXE(0x02bce8d8)); uint32_t nb = m ? rd32(m + 0x18) : 0; char **bk = m ? (char **)rd64(m + 0x10) : NULL;
        for (uint32_t b = 0; bk && b < nb && b < 4096; b++)
            for (char *nd = (char *)rd64(bk + b); nd && g_iwN < 512; nd = (char *)rd64(nd + 8)) { g_iwHash[g_iwN] = rd32(nd); g_iwPrev[g_iwN++] = 0; }
    }
    for (int k = 0; k < g_iwN; k++) {
        float v = ((GetLevel_t)EXE(0x00b445d0))(st, g_iwHash[k]);
        if ((v - g_iwPrev[k] > 0.02f || g_iwPrev[k] - v > 0.02f) && (H->frame % 6 == 0 || v - g_iwPrev[k] > 0.5f || g_iwPrev[k] - v > 0.5f)) bot_log("inwatch: %08x %.3f -> %.3f", g_iwHash[k], g_iwPrev[k], v);   // (0.02: the analog aim axes too)
        g_iwPrev[k] = v;
    }
}
// Tank gunnery inputs (inwatch on the user's T-90 / M1, 2026-11-05): turret yaw axis 3cb631f5, barrel pitch axis d30e818e (analog, ~+-0.6
// from a mouse), FIRE = 3caf8530 + 5dcb783a together (main gun / coax), switch weapon 33ebbc10.
static float g_turYaw[MAX_BOTS], g_turPitch[MAX_BOTS]; static unsigned char g_turOn[MAX_BOTS], g_turFire[MAX_BOTS];
// Helicopter inputs (inwatch on the user's Z-11, server 1, 2026-11-05): collective up e5a74ae0 / down d2620df7 (0..1), yaw (pedals) 8d79a3e7,
// pitch d30e818e, roll 3cb631f5 (-1..1), fire 3caf8530. Their signs are learned in the air (heli_fly's calibration).
static float g_hcUp[MAX_BOTS], g_hcDown[MAX_BOTS], g_hcYaw[MAX_BOTS], g_hcPitch[MAX_BOTS], g_hcRoll[MAX_BOTS]; static unsigned char g_hcOn[MAX_BOTS], g_hcFire[MAX_BOTS];
static unsigned g_adsUntil[MAX_BOTS], g_adsSince[MAX_BOTS]; static unsigned char g_adsOn[MAX_BOTS]; static int g_adsBad;   // aim down sights: wanted until / up since this frame; no place for the level found
static void ads_input(int i, void *st);
static void inject_inputs(char *pl)
{
    if (g_inWatch && pl == g_inWatch) inwatch_tick(pl);
    int i = bot_index(pl);
    if (i < 0) return;
    void *st = (void *)rd64(pl + 0x14a0);
    if (!st) return;
    ads_input(i, st);
    if (g_pitchCmdOn[i]) ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0xd30e818eu, g_pitchCmd[i]);
    if (g_hcOn[i]) {
        ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0xe5a74ae0u, g_hcUp[i]); ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0xd2620df7u, g_hcDown[i]);
        ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0x8d79a3e7u, g_hcYaw[i]); ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0xd30e818eu, g_hcPitch[i]);
        ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0x3cb631f5u, g_hcRoll[i]);
        if (g_hcFire[i]) { ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0x3caf8530u, 1.0f); g_hcFire[i]--; }
    }
    if (g_turOn[i]) {
        ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0x3cb631f5u, g_turYaw[i]);
        ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0xd30e818eu, g_turPitch[i]);
        if (g_turFire[i]) { ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0x3caf8530u, 1.0f); ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, 0x5dcb783au, 1.0f); g_turFire[i]--; }
    }
    if (g_pressUntil[i] > H->frame) ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, g_pressHash[i], 1.0f);
    if (!g_inject[i].n) return;
    for (int k = 0; k < g_inject[i].n; k++) ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, g_inject[i].hash[k], g_inject[i].val[k]);
}
#define NPROBES ((int)(sizeof kProbes / sizeof kProbes[0]))
static unsigned char *g_probeMem;          // per probe 256 bytes: stub (0..127) + trampoline (128..255)
static int g_probeOn[NPROBES];
static volatile LONG g_probeCalls[NPROBES];
static int g_probeVerbose = 1;              // log every call (first 200 per probe), else only counts

// What humans of each team used last (learned by the probes): spawn entity (+ its vtable, to spot a freed one) and blueprint.
typedef struct Learned { uint64_t spawnEnt[3], spawnVt[3], blueprint[3], level; } Learned;   // level: what they were learned on
#define LEARNED ((Learned *)(H->reserved + 0))
static int is_bot_player(uint64_t pl);
static uint64_t current_level(void);

static const char *ptr_desc(uint64_t v, char *buf, int n)
{
    buf[0] = 0;
    if (v < 0x10000 || v > 0x7fffffffffffull) return buf;
    uint64_t vt = rd64((void *)v);
    if (vt == (uint64_t)(H->exeBase + RVA_PLAYER_VTABLE)) { char nm[40]; snprintf(buf, n, " [player %s]", player_name((char *)v, nm, sizeof nm)); }
    else if (vt >= (uint64_t)H->exeBase + 0x1cf2000 && vt < (uint64_t)H->exeBase + 0x25de000) snprintf(buf, n, " [vt+%llx]", (unsigned long long)(vt - (uint64_t)H->exeBase));
    return buf;
}

// regs: [0] rax [1] r9 [2] r8 [3] rdx [4] rcx [5] return address [6..9] home space [10] arg5 [11] arg6
void probe_hit(int id, uint64_t *regs)
{
    LONG n = InterlockedIncrement(&g_probeCalls[id]);
    if (kProbes[id].rva == 0x00237f80) {   // every message passes here: only log network messages from a player's connection
        uint64_t m = regs[3], conn = rd64((void *)(m + 0x28));
        if (rd32((void *)(m + 8)) != 0xc67d277b || !conn || !rd64((void *)(conn + 0xad0))) return;
        static volatile LONG s_netMsgs;
        n = InterlockedIncrement(&s_netMsgs);
    }
    if (kProbes[id].rva == 0x0025e220 || kProbes[id].rva == 0x00bd7570) {   // selectSpawn(ext, entity) / setBlueprint(player, bp)
        uint64_t pl = kProbes[id].rva == 0x0025e220 ? regs[4] - rd32(EXE(RVA_EXT_OFFSET)) : regs[4];
        int team = (int)rd32((void *)(pl + OFF_PLAYER_TEAM));
        uint64_t ret = regs[5] - (uint64_t)H->exeBase;
        int fromPseudo = ret >= 0x0025dba0 && ret < 0x0025dd8d;   // PseudoPlayer spawn routine (engine test bots)
        if (regs[3] && !is_bot_player(pl) && !fromPseudo && (team == 1 || team == 2)) {
            if (kProbes[id].rva == 0x0025e220) {
                if (LEARNED->spawnEnt[team] != regs[3]) bot_log("learn: team %d humans spawn from entity %llx (vt+%llx)", team,
                    (unsigned long long)regs[3], (unsigned long long)(rd64((void *)regs[3]) - (uint64_t)H->exeBase));
                if (LEARNED->level != current_level()) { memset(LEARNED, 0, sizeof *LEARNED); LEARNED->level = current_level(); }
                LEARNED->spawnEnt[team] = regs[3]; LEARNED->spawnVt[team] = rd64((void *)regs[3]);
            } else {
                if (LEARNED->blueprint[team] != regs[3]) bot_log("learn: team %d blueprint %llx", team, (unsigned long long)regs[3]);
                if (LEARNED->level != current_level()) { memset(LEARNED, 0, sizeof *LEARNED); LEARNED->level = current_level(); }
                LEARNED->blueprint[team] = regs[3];
            }
        }
    }
    if (kProbes[id].rva == 0x002638b0) { g_pseudoMgr = (void *)regs[4]; return; }
    if (kProbes[id].rva == 0x00bd9210) { inject_inputs((char *)regs[4]); return; }
    if (kProbes[id].rva == 0x00258a10) {   // VeniceNetworkOrderMessage: +0x40 sender ref, +0x50 target ref (player = ref - 0x13d0), +0x60 type
        char *m = (char *)regs[3], nm1[40] = "?", nm2[40] = "-";
        uint64_t r1 = rd64(m + 0x48), r2 = rd64(m + 0x58);
        uint64_t s1 = rd64(m + 0x40) && rd64((void *)rd64(m + 0x40)) ? (r1 & ~3ull) : 0, s2 = rd64(m + 0x50) && rd64((void *)rd64(m + 0x50)) ? (r2 & ~3ull) : 0;
        if (s1) player_name((char *)(s1 - 0x13d0), nm1, sizeof nm1);
        if (s2) player_name((char *)(s2 - 0x13d0), nm2, sizeof nm2);
        bot_log("order: %s -> %s: %s (type %u)", nm1, nm2, order_name(rd32(m + 0x60)), rd32(m + 0x60));
        if (s1 && g_ordN < 8) { g_ord[g_ordN].from = (char *)(s1 - 0x13d0); g_ord[g_ordN].to = s2 ? (char *)(s2 - 0x13d0) : NULL; g_ord[g_ordN].type = rd32(m + 0x60); g_ordN++; }
        return;
    }
    if (kProbes[id].rva == 0x0029ea10) {   // the order's voice / event: (this = the SENDER's own object, msg)
        char *t = (char *)regs[4], *ent = ((char *(*)(void *))EXE(0x010353c0))(t), nm[40] = "?";
        char *own = ent ? (char *)rd64(ent + 0xb8) : NULL;
        if (own) player_name(own, nm, sizeof nm);
        bot_log("voice: this %p (vt +%llx) entity %p (vt +%llx) owner %s %p type %u", t, (unsigned long long)(rd64(t) - (uint64_t)H->exeBase), ent,
                ent ? (unsigned long long)(rd64(ent) - (uint64_t)H->exeBase) : 0ull, nm, own, rd32((char *)regs[3] + 0x60));
        return;
    }
    if (kProbes[id].rva == 0x0029f290) {   // the real VeniceNetworkOrderMessage handler (this, msg): this = the radio state it sets
        char *m = (char *)regs[3], *snd = (char *)rd64(m + 0x48), nm[40] = "?";
        uint64_t s1 = rd64(m + 0x40) && rd64((void *)rd64(m + 0x40)) ? ((uint64_t)snd & ~3ull) : 0;
        if (s1) player_name((char *)(s1 - 0x13d0), nm, sizeof nm);
        char *r = (char *)regs[4]; int have = 0;
        for (int k = 0; k < g_radioN; k++) if (g_radio[k] == r) have = 1;
        if (!have && g_radioN < 256) { g_radio[g_radioN++] = r; if (g_radioN % 20 == 1) bot_log("radio: %d receiver(s) known (from %s)", g_radioN, nm); }
        return;
    }
    if (kProbes[id].rva == 0x00b5aba0) {   // WeaponFiring::update(this): collect the live WeaponFiring objects
        char *w = (char *)regs[4];
        for (int k = 0; k < g_wfN; k++) if (g_wf[k] == w) { g_wfAt[k] = H->frame; return; }
        if (g_wfN < 256) { g_wfAt[g_wfN] = H->frame; g_wf[g_wfN++] = w; }
        else {   // full: reuse the slot updated longest ago (dead / dropped weapons)
            int o = 0; for (int k = 1; k < g_wfN; k++) if (g_wfAt[k] < g_wfAt[o]) o = k;
            g_wf[o] = w; g_wfAt[o] = H->frame;
        }
        return;
    }
    if (kProbes[id].rva == 0x002a0130) {   // the spotting message (research, 2026-11-05): what a human's Q sends - players / soldiers it names
        char *msg = (char *)regs[3], tn[64] = "?", line[600]; char *pls[128]; int n = all_players(pls, 128), o;
        if (msg != g_spotOwn && safe_read(msg, g_spotTpl, sizeof g_spotTpl)) g_spotHave = 1;   // (a real one: the template for the bots' spots)
        if (msg == g_spotOwn || !g_spotLog) return;   // (research logging - "spotlog 1"; the bots' spots use markSpotted now)
        {   // every component the server hands a real message to (the bots' spots go to all of them too)
            char *cp = (char *)regs[4]; int have = 0;
            for (int k = 0; k < g_spotCompN; k++) if (g_spotComp[k] == cp) have = 1;
            if (!have && g_spotCompN < 256) g_spotComp[g_spotCompN++] = cp;
        }
        { static char *lastMsg; if (msg == lastMsg) return; lastMsg = msg; }   // (one line per message, not one per target component it is handed to)
        type_name(msg, tn, sizeof tn);
        o = snprintf(line, sizeof line, "spot: handler %p msg %p (%s):", (void *)regs[4], msg, tn);
        for (int q = 0; q < 0x100 / 8 && o < 560; q++) {
            uint64_t v = rd64(msg + q * 8);
            for (int k = 0; k < n && v > 0x10000; k++) {
                char pn[40]; uint64_t pp = (uint64_t)pls[k], ss = (uint64_t)player_soldier(pls[k]);
                if (v >= pp && v < pp + 0x2600) o += snprintf(line + o, sizeof line - o, " +%x=player+%llx %s", q * 8, (unsigned long long)(v - pp), player_name(pls[k], pn, sizeof pn));
                else if (ss && v >= ss && v < ss + 0x1400) o += snprintf(line + o, sizeof line - o, " +%x=soldier+%llx %s", q * 8, (unsigned long long)(v - ss), player_name(pls[k], pn, sizeof pn));
            }
        }
        bot_log("%s", line);
        o = snprintf(line, sizeof line, "spot:   qwords:");
        for (int q = 0; q < 0x80 / 8 && o < 560; q++) o += snprintf(line + o, sizeof line - o, " %llx", (unsigned long long)rd64(msg + q * 8));
        bot_log("%s", line);
        return;
    }
    if (kProbes[id].rva == 0x00255f90) {   // DAMAGE (found 2026-11-04 with hwbp + probes): (rcx = the victim's BFServerSoldierHealthComponent,
        // [rcx +0xc0] = its soldier; rdx = the giver record, [rdx +0x178] = the attacker's player; r8 = ServerDamageInfo, +0x88 = damage)
        char *vs = (char *)rd64((char *)regs[4] + 0xc0), *att = (char *)rd64((char *)regs[3] + 0x178); float dmg = 0;
        safe_read((char *)regs[2] + 0x88, &dmg, 4);
        if (vs) damage_seen(vs, att, dmg);
        return;
    }
    if (kProbes[id].rva == 0x0023d160) {   // ServerCapturePointEntity::update(this): remember every capture point
        char *e = (char *)regs[4];
        for (int k = 0; k < g_flagN; k++) if (g_flag[k] == e) return;
        if (g_flagN < 32) { g_flag[g_flagN++] = e; bot_log("flags: capture point #%d = %p (vt+%llx)", g_flagN - 1, e, (unsigned long long)(rd64(e) - (uint64_t)H->exeBase)); }
        return;
    }   // pseudo step: input built, soldier not stepped yet   // every frame: just remember the manager
    if (id == PROBE_KIT_MSG) {   // onKitMessage(comp, msg): a human's kit -> the same message to every bot of that team
        uint32_t type = rd32((void *)(regs[3] + 0xc)), off = rd32(EXE(RVA_KIT_COMP_OFFSET));
        uint64_t pl = regs[4] - off;
        if ((type == MSG_SELECTED_WEAPON || type == MSG_SELECTED_UNLOCKS) && !is_bot_player(pl) && g_kitMirror) {
            int team = (int)rd32((void *)(pl + OFF_PLAYER_TEAM)), k = 0;
            static int s_inMirror;
            if (!s_inMirror) {
                s_inMirror = 1;
                for (int i = 0; i < H->botCount; i++)
                    if ((int)rd32((char *)H->bots[i] + OFF_PLAYER_TEAM) == team) {
                        ((KitMsg_t)(g_probeMem + id * 256 + 128))((char *)H->bots[i] + off, (void *)regs[3]);   // the trampoline = the original
                        k++;
                    }
                s_inMirror = 0;
            }
            if (k && n <= 400) bot_log("kit: %s from a team %d human mirrored to %d bot(s)", type == MSG_SELECTED_WEAPON ? "weapon" : "unlocks", team, k);
        }
        return;
    }
    if (!g_probeVerbose || n > 200) return;
    char d1[64], d2[64], d3[64], d4[64], d5[64], extra[96] = "";
    if (kProbes[id].rva == 0x00237f80) {   // onMessage(mgr, msg): msg +8 category, +0xc type, +0x28 connection
        uint64_t m = regs[3];
        uint64_t conn = rd64((void *)(m + 0x28)), pl = conn ? rd64((void *)(conn + 0xad0)) : 0;
        char nm[40] = "";
        if (pl) player_name((char *)pl, nm, sizeof nm);
        snprintf(extra, sizeof extra, " msg %08x/%08x player %s", rd32((void *)(m + 8)), rd32((void *)(m + 0xc)), nm);
    }
    bot_log("probe %s #%ld: rcx %llx%s rdx %llx%s r8 %llx%s r9 %llx%s a5 %llx%s ret +%llx%s", kProbes[id].name, n,
            (unsigned long long)regs[4], ptr_desc(regs[4], d1, 64), (unsigned long long)regs[3], ptr_desc(regs[3], d2, 64),
            (unsigned long long)regs[2], ptr_desc(regs[2], d3, 64), (unsigned long long)regs[1], ptr_desc(regs[1], d4, 64),
            (unsigned long long)regs[10], ptr_desc(regs[10], d5, 64), (unsigned long long)(regs[5] - (uint64_t)H->exeBase), extra);
}

static void put_jmp(unsigned char *at, void *to) { at[0] = 0xFF; at[1] = 0x25; *(uint32_t *)(at + 2) = 0; *(uint64_t *)(at + 6) = (uint64_t)to; }

static void probes_install(void)
{
    if (!g_probeMem) g_probeMem = VirtualAlloc(NULL, 256 * NPROBES, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    int on = 0;
    for (int i = 0; i < NPROBES; i++) {
        if (g_probeOn[i]) { on++; continue; }
        unsigned char *t = (unsigned char *)EXE(kProbes[i].rva);
        if (memcmp(t, kProbes[i].bytes, kProbes[i].steal)) { bot_log("probe %s: bytes differ - skipped", kProbes[i].name); continue; }
        unsigned char *st = g_probeMem + i * 256, *tr = st + 128, *c = st;
        memcpy(tr, t, kProbes[i].steal);
        put_jmp(tr + kProbes[i].steal, t + kProbes[i].steal);
        static const unsigned char pre[] = {0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x50, 0x48, 0x83, 0xEC, 0x60,   // push rcx rdx r8 r9 rax; sub rsp,60
            0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20, 0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30, 0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40,
            0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50};                                                        // movdqu xmm0-3
        static const unsigned char post[] = {0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20, 0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,
            0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40, 0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50, 0x48, 0x83, 0xC4, 0x60,
            0x58, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59};
        memcpy(c, pre, sizeof pre); c += sizeof pre;
        *c++ = 0xB9; *(uint32_t *)c = i; c += 4;                                  // mov ecx, id
        *c++ = 0x48; *c++ = 0x8D; *c++ = 0x54; *c++ = 0x24; *c++ = 0x60;          // lea rdx, [rsp+0x60]
        *c++ = 0x48; *c++ = 0xB8; *(uint64_t *)c = (uint64_t)probe_hit; c += 8;   // mov rax, probe_hit
        *c++ = 0xFF; *c++ = 0xD0;                                                 // call rax
        memcpy(c, post, sizeof post); c += sizeof post;
        put_jmp(c, tr);
        DWORD old;
        VirtualProtect(t, kProbes[i].steal, PAGE_EXECUTE_READWRITE, &old);
        put_jmp(t, st);
        memset(t + 14, 0x90, kProbes[i].steal - 14);
        VirtualProtect(t, kProbes[i].steal, old, &old);
        FlushInstructionCache(GetCurrentProcess(), t, kProbes[i].steal);
        g_probeOn[i] = 1; on++;
    }
    bot_log("probes: %d of %d hooked", on, NPROBES);
}

static void probes_remove(void)
{
    for (int i = 0; i < NPROBES; i++) {
        if (!g_probeOn[i]) continue;
        unsigned char *t = (unsigned char *)EXE(kProbes[i].rva);
        DWORD old;
        VirtualProtect(t, kProbes[i].steal, PAGE_EXECUTE_READWRITE, &old);
        memcpy(t, kProbes[i].bytes, kProbes[i].steal);
        VirtualProtect(t, kProbes[i].steal, old, &old);
        FlushInstructionCache(GetCurrentProcess(), t, kProbes[i].steal);
        g_probeOn[i] = 0;
    }
}

static char *player_ext(char *pl) { return pl + rd32(EXE(RVA_EXT_OFFSET)); }
#define OFF_EXT_CLANTAG 0x31a   // char[5], the scoreboard / kill feed clan tag

// The blueprint a human of this team last spawned with (players' +0x1560), else NULL.
static void *team_blueprint(int team)
{
    char *pl[128];
    int n = all_players(pl, 128);
    for (int i = 0; i < n; i++)
        if (bot_index(pl[i]) < 0 && player_team(pl[i]) == team && rd64(pl[i] + OFF_PLAYER_BLUEPRINT)) return (void *)rd64(pl[i] + OFF_PLAYER_BLUEPRINT);
    return NULL;
}

static void cmd_spawn(const char *args)
{
    int b = -1, flag = 1;
    sscanf(args, "%d %d", &b, &flag);
    if (b < 0 || b >= H->botCount) { bot_log("spawn <bot#> [flag 0|1]"); return; }
    char *pl = H->bots[b], *ext = player_ext(pl), nm[40];
    uint64_t ref = rd64(ext + OFF_EXT_SPAWN_REF), flagPtr = rd64(EXE(RVA_AUTO_SPAWN_FLAG));
    float timer = 0;
    safe_read(pl + OFF_PLAYER_SPAWN_TIMER, &timer, 4);
    void *bp = (void *)rd64(pl + OFF_PLAYER_BLUEPRINT);
    int team = player_team(pl);
    if (!bp && (team == 1 || team == 2) && LEARNED->blueprint[team]) bp = (void *)LEARNED->blueprint[team];
    if (bp && !rd64(pl + OFF_PLAYER_BLUEPRINT)) { ((PlayerPtr_t)EXE(RVA_PLAYER_SET_BLUEPRINT))(pl, bp); bot_log("spawn: blueprint %p (learned)", bp); }
    if (!bp && (bp = team_blueprint(team)) != NULL) {
        ((PlayerPtr_t)EXE(RVA_PLAYER_SET_BLUEPRINT))(pl, bp);
        bot_log("spawn: %s gets its team's blueprint %p from a human", player_name(pl, nm, sizeof nm), bp);
    }
    bot_log("spawn: %s team %d ext %p spawnref %llx (entity %llx) autoflag %llx=%d timer %.2f blueprint %llx controlled %llx",
            player_name(pl, nm, sizeof nm), player_team(pl), ext, (unsigned long long)ref, (unsigned long long)(ref ? rd64((void *)ref) : 0),
            (unsigned long long)flagPtr, flagPtr ? (int)(rd32((void *)flagPtr) & 0xff) : -1, timer,
            (unsigned long long)rd64(pl + OFF_PLAYER_BLUEPRINT), (unsigned long long)rd64(pl + OFF_PLAYER_CONTROLLED));
    if (LEARNED->level && LEARNED->level != current_level()) memset(LEARNED, 0, sizeof *LEARNED);
    if ((team == 1 || team == 2) && LEARNED->spawnEnt[team]) {
        uint64_t e = LEARNED->spawnEnt[team];
        if (rd64((void *)e) != LEARNED->spawnVt[team]) { bot_log("spawn: the learned team %d spawn entity is gone (map change?)", team); LEARNED->spawnEnt[team] = 0; }
        else bot_log("spawn: selectSpawn(learned entity %llx) -> %d", (unsigned long long)e, ((ExtPtr_t)EXE(RVA_EXT_SELECT_SPAWN))(ext, (void *)e));
    } else bot_log("spawn: no spawn point learned for team %d yet - a human of that team must deploy once", team);
    unsigned char r = ((ExtBool_t)EXE(RVA_EXT_REQUEST_SPAWN))(ext, (unsigned char)flag);   // a human's deploy passes 1
    ref = rd64(ext + OFF_EXT_SPAWN_REF);
    bot_log("spawn: requestSpawn -> %d; spawnref now %llx (entity %llx), controlled %llx", r, (unsigned long long)ref,
            (unsigned long long)(ref ? rd64((void *)ref) : 0), (unsigned long long)rd64(pl + OFF_PLAYER_CONTROLLED));
}

#define RVA_PLAYER_SOLDIER 0x01186ab0   // ServerSoldierEntity* ServerPlayer::getSoldier(pl) (alive soldier or NULL)
#define VT_SOLDIER_KILL    0x2c0        // soldier vtable slot: kill(bool) - what admin.movePlayer uses
typedef void *(*PlayerGet_t)(void *pl);
typedef void (*SoldierKill_t)(void *soldier, unsigned char b);
static int all_players(char **out, int max);
// (CRASH 2026-11-05 09:55, server 1: the Pilot taxi kept a player it was picking up; that player left and getSoldier on the freed
//  object read through -1. A player pointer is now checked against the live player list first - every stored one is safe.)
static void *player_soldier(void *pl)
{
    if (!pl) return NULL;
    char *pls[256]; int n = all_players(pls, 256), ok = 0;
    for (int k = 0; k < n && !ok; k++) if (pls[k] == pl) ok = 1;
    for (int k = 0; k < H->botCount && !ok; k++) if (H->bots[k] == pl) ok = 1;   // (a bot just added this frame)
    return ok ? ((PlayerGet_t)EXE(RVA_PLAYER_SOLDIER))(pl) : NULL;
}
static void cmd_kill(const char *args)
{
    int b = -1;
    sscanf(args, "%d", &b);
    if (b < 0 || b >= H->botCount) { bot_log("kill <bot#>"); return; }
    void *so = player_soldier(H->bots[b]);
    if (!so) { bot_log("kill: bot %d has no soldier", b); return; }
    uint64_t vt = rd64(so);
    ((SoldierKill_t)rd64((void *)(vt + VT_SOLDIER_KILL)))(so, 1);
    bot_log("kill: bot %d soldier %p (vt+%llx) killed; controlled now %llx", b, so, (unsigned long long)(vt - (uint64_t)H->exeBase),
            (unsigned long long)rd64((char *)H->bots[b] + OFF_PLAYER_CONTROLLED));
}

// dump <hex addr> <hex len> <file> - raw memory to Battlefield_4_Server\<file> (unreadable pages as 0xCC)
static void cmd_dump(const char *args)
{
    char a[40] = "", fn[64] = "";
    unsigned len = 0;
    if (sscanf(args, "%39s %x %63s", a, &len, fn) != 3 || len > 0x100000 || strpbrk(fn, "\\/:")) { bot_log("dump <addr> <len> <file>"); return; }
    char *p = (char *)strtoull(a, NULL, 16), *buf = malloc(len);
    for (unsigned o = 0; o < len; o += 8) if (!safe_read(p + o, buf + o, len - o < 8 ? len - o : 8)) memset(buf + o, 0xCC, len - o < 8 ? len - o : 8);
    FILE *f = fopen(fn, "wb");
    if (f) { fwrite(buf, 1, len, f); fclose(f); }
    free(buf);
    bot_log("dump: %u bytes at %p -> %s", len, p, fn);
}

// ---- Driving a pseudo bot: the engine's PseudoPlayer input update (0x264c70) turns these fields into input every frame ----
// pp = PseudoPlayer (= player+0x14a0 input - 0x10). +0x310 timer: < 0 -> DICE's random input re-rolls everything; +0x314 action
// count, +0x318.. action indices 1..19 (digital buttons, jump table at 0x265240).
// VERIFIED live 2026-11-04 (the user watched): +0x32c = forward (>0) / back (<0, a second input) - 1.0 walks ~4 m/s;
// +0x330 = turn (1.0 = a full 360 deg in ~3 s, sign TBD); +0x334 = strafe (1.0 = right).
// Action indices (pseudo-bot digital buttons) - mapped live with the user 2026-11-04, one at a time:
#define ACT_SPRINT      1   // = input 3ff1a9ca: 3.9 -> 6.4 m/s (found by sprintscan 2026-11-04; "nothing" while standing)
#define ACT_JUMP        2   // also stands up from prone
#define ACT_CROUCH      3   // held
#define ACT_PRONE       4   // held: prone while held, up when released (2026-11-04 - not a toggle for these bots)
#define OFF_SOLDIER_POSE 0x630   // int: 0 stand, 1 crouch, 2 prone; +4 the stance being changed to (found 2026-11-04 - BF3's +0x2d0 pair)
static unsigned char g_prone[MAX_BOTS];
#define ACT_FIRE        5   // 6 fires too; with gadget 1 out it places it (ammo / med bag)
#define ACT_RELOAD      8
#define ACT_TOGGLE_WPN  9   // primary <-> secondary
#define ACT_PRIMARY    10   // always the primary - reliable
#define ACT_KNIFE      11   // melee (the knife stays out: ACT_PRIMARY after)
#define ACT_GRENADE    12
#define ACT_GADGET1    13   // class gadget 1 (ammo / med kit ...), then ACT_FIRE
#define ACT_GADGET2    14   // class gadget 2 (e.g. XM25 / launcher)
// Direct weapon inputs (inject - more reliable than the pseudo actions, user-mapped 2026-11-04):
#define IN_SECONDARY    0x33ebbc10u
#define IN_QUICK_GADGET1 0x33ebbc11u   // drops gadget 1's item (bag) without changing weapon
#define IN_THROW_GADGET2 0x33ebbc16u   // takes out kit slot entry 5's item and throws it (a medic's med bag)
#define IN_PRIMARY      0x33ebbc13u
#define IN_GADGET1      0x33ebbc16u   // selects gadget 1 and throws it
// 1, 7, 17, 18, 19: nothing seen. 15 / 16: weapon scroll - unreliable, don't use.
#define PP_TIMER   0x310
#define PP_NACT    0x314
#define PP_ACTS    0x318
#define PP_FORWARD 0x32c
#define PP_TURN    0x330
#define PP_STRAFE  0x334
typedef struct BotDrive { int on; float fwd, strafe, turn; int nact; int act[5];
                          int mode; float tx, tz; char follow[24];
                          float px, pz; unsigned progAt, jumpUntil, vaultUntil, nudgeUntil;
                          float sx, sz; int stuckN; unsigned sideUntil; float side;
                          float yaw; int yawOk; float hx, hz; unsigned hAt; int sprint; unsigned backUntil, jumpStart;
                          int aimOn; float aimPitch; char aimAt[24]; int manual;
                          char *enemy; unsigned seenAt, burstAt; int firing; unsigned fireFrames, reloadUntil; int pistol; unsigned swapAt; } BotDrive;   // manual: console-driven, brain off   // aim: hold a pitch / face a player   // heading estimate (see heading_tick)   // mode 0 manual, 1 goto point, 2 follow player
// (Was in the host block at +512: BotDrive grew to ~200 bytes x MAX_BOTS - past the 4 KB block and over BOT_CLASS at +3584.
//  Core memory now: a reload resets bots' current orders; the brain re-picks within a second.)
static BotDrive g_drive[MAX_BOTS];
#define DRIVE(i) (&g_drive[i])
static char *bot_pp(int i) { uint64_t in = rd64((char *)H->bots[i] + OFF_PLAYER_INPUT); return in ? (char *)(in - 0x10) : NULL; }
// Soldier transform (VERIFIED 2026-11-04): rows at soldier +0x10d0 (right), +0x10e0 (up), +0x10f0 (forward), +0x1100 (position).
#define OFF_SOLDIER_FORWARD 0x10f0
#define OFF_SOLDIER_POS     0x1100
#define OFF_SOLDIER_PITCH   0x560   // VERIFIED 2026-11-04: radians, clamped to +-pi/2; pitch input d30e818e ~12 rad/s at 1.0
#define PITCH_SIGN          (1.0f)  // +pitch input raises +0x560 (which way is "up": see PITCH_UP)
#define PITCH_UP            (1.0f)  // +1 if +0x560 > 0 looks up (to be confirmed by eye)
#define HASH_PITCH          0xd30e818eu
#define OFF_SOLDIER_YAW     0x55c   // VERIFIED 2026-11-04: heading in radians = atan2(dx, dz) of travel (range -2pi..0);
                                    // read-only (a per-frame copy - writing it does nothing). Turn input 0.3 ~ 3 rad/s.
#define TURN_SIGN (-1.0f)   // +turn input LOWERS atan2(dx, dz) of the travel direction (calibrated on land 2026-11-04: +0.5 for 1 s = -2.5 rad)
#include <math.h>
static void route_point(int i, const float *pos, float tx, float ty, float tz, float *ox, float *oz, int *last);
// Due north is the seam of the soldier's -2pi..0 yaw: a heading there reads ~0 one frame and ~-2pi the next (atan2's sign
// flips) - the bot turned one way, then the other, for 45 s in a Wavebreaker tunnel (2026-11-05 11:12, "trapped" and redeployed).
// Within 0.25 rad of the seam: the end nearer its current yaw.
static float seam_pick(float want, float yaw)
{
    if (want > -0.25f && yaw < -3.14159265f) return want - 6.2831853f < -6.2831853f ? -6.2831853f : want - 6.2831853f;
    if (want < -6.2831853f + 0.25f && yaw > -3.14159265f) return want + 6.2831853f > 0 ? 0.0f : want + 6.2831853f;
    return want;
}
static float g_driveTy[MAX_BOTS] = {[0 ... MAX_BOTS - 1] = NAN};
static unsigned char g_directGoal[MAX_BOTS];   // goto straight at the target (no route)   // the goal's height when it matters (NAN: the planner picks the level)
static int goal_fix(const float *pos, float *tx, float *ty, float *tz);
static double perf_now_ms(void);
static int *g_twoLab, g_twoBig;
static float wrap_pi(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }
static char *find_player_by_name(const char *nm)
{
    char *pl[128], tmp[40];
    int n = all_players(pl, 128);
    for (int k = 0; k < n; k++) if (!_stricmp(player_name(pl[k], tmp, sizeof tmp), nm)) return pl[k];
    return NULL;
}
// Heading: the soldier's matrix rotation (+0x10f0) is NOT reliable (it reads identity for long stretches), so BotMod keeps
// its own: the turn input integrated at the measured rate (1.0 = 360 deg / 3 s), corrected by the direction of travel
// whenever the bot walks forward without strafing (> 0.4 m over 10 frames).
#define TURN_RATE 5.0f     // rad/s at turn input 1.0 (calibrated: 0.5 x 1 s = 2.5-2.7 rad; 2.1 made the estimate drift off)
static void heading_tick(int i, BotDrive *d, float fwdNow)
{
    char *so = player_soldier(H->bots[i]);
    float pos[3];
    if (!so || !safe_read(so + OFF_SOLDIER_POS, pos, 12)) return;   // (keep the estimate over a brief gap - vaults)
    d->yaw = wrap_pi(d->yaw + TURN_SIGN * d->turn * TURN_RATE / 60.0f);
    if (H->frame - d->hAt >= 10) {
        float dx = pos[0] - d->hx, dz = pos[2] - d->hz;
        if (fwdNow > 0.4f && fabsf(d->strafe) < 0.1f && fabsf(d->turn) < 0.5f && dx * dx + dz * dz > 0.04f && dx * dx + dz * dz < 25.0f) {
            float m = atan2f(dx, dz);
            d->yaw = d->yawOk ? wrap_pi(d->yaw + 0.5f * wrap_pi(m - d->yaw)) : m;
            d->yawOk = 1;
        }
        d->hx = pos[0]; d->hz = pos[2]; d->hAt = H->frame;
    }
}

// goto / follow: face the target (proportional turn), walk while roughly facing it, stop within `stop` m.
// The soldier's physics character position (vec3): [[soldier +0x240] +0x88] +0x120. Writing soldier +0x1100 does nothing
// (overwritten from this every frame); writing this moves the soldier on the server (found 2026-11-04 for the vault).
static float *soldier_phys_pos(char *so)
{
    char *a = (char *)rd64(so + 0x240), *c = a ? (char *)rd64(a + 0x88) : NULL;
    float t[3];
    return c && safe_read(c + 0x120, t, 12) ? (float *)(c + 0x120) : NULL;
}

// ---- Vault assist (2026-11-04): a pseudo bot's vault plays on the clients but the SERVER never moves it over (the vault is
// animation-driven; for a human the client's movement carries it) - the user saw it vault "perfectly" and get teleported
// back behind the barrier. So BotMod checks the obstacle with rays (low hit, clear at head height, ground on the far side),
// presses jump (the clients play the vault) and carries the physics character over itself in VA_FRAMES.
#define VA_FRAMES 42
static unsigned g_vaAt[MAX_BOTS];
static float g_vaP0[MAX_BOTS][3], g_vaP1[MAX_BOTS][3], g_vaTop[MAX_BOTS];
static int ray_hit(const float *a, const float *b, float *hit, float *nrm);
static int g_rayMask, g_rayFlags;
// 1 and the plan stored if the bot (at pos, facing yaw) has a vaultable obstacle right in front of it.
static const char *g_vaWhy = "";
static int g_vaVerbose;
static int vault_plan_rays(int i, const float *pos, float yaw);
static int vault_plan(int i, const float *pos, float yaw)
{
    int keepM = g_rayMask, keepF = g_rayFlags, ok;
    g_rayMask = 0xffff; g_rayFlags = 0x14;
    ok = vault_plan_rays(i, pos, yaw);
    g_rayMask = keepM; g_rayFlags = keepF;
    return ok;
}
static int vault_plan_rays(int i, const float *pos, float yaw)
{
    float dx = sinf(yaw), dz = cosf(yaw), h[3], n[3];
    float lo0[3] = {pos[0] + dx * 0.3f, pos[1] + 0.6f, pos[2] + dz * 0.3f}, lo1[3] = {pos[0] + dx * 1.5f, pos[1] + 0.6f, pos[2] + dz * 1.5f};
    if (ray_hit(lo0, lo1, h, n) <= 0) { g_vaWhy = "nothing at knee height"; return 0; }   // not what stops it
    float wall = sqrtf((h[0] - pos[0]) * (h[0] - pos[0]) + (h[2] - pos[2]) * (h[2] - pos[2]));
    float hi0[3] = {pos[0] + dx * 0.3f, pos[1] + 2.0f, pos[2] + dz * 0.3f}, hi1[3] = {pos[0] + dx * (wall + 1.6f), pos[1] + 2.0f, pos[2] + dz * (wall + 1.6f)};
    if (ray_hit(hi0, hi1, h, n) > 0) { g_vaWhy = "blocked at 2 m (too tall)"; return 0; }
    // the obstacle's top: down from 2 m just past its face
    float t0[3] = {pos[0] + dx * (wall + 0.15f), pos[1] + 2.0f, pos[2] + dz * (wall + 0.15f)}, t1[3] = {t0[0], pos[1] - 0.5f, t0[2]}, top;
    top = ray_hit(t0, t1, h, n) > 0 ? h[1] : pos[1] + 1.2f;
    if (g_vaVerbose) bot_log("vault: face %.2f m ahead, top %.2f (%.2f up)", wall, top, top - pos[1]);
    // landing: ground ~0.9-2.9 m past the face, not a drop of more than 4 m
    float best = -1e9f, land[3] = {0, 0, 0};
    for (float d = wall + 0.9f; d <= wall + 2.9f && best < -1e8f; d += 0.4f) {   // (HESCOs are ~1 m deep)
        float l0[3] = {pos[0] + dx * d, top + 0.5f, pos[2] + dz * d}, l1[3] = {l0[0], pos[1] - 4.0f, l0[2]};
        int got = ray_hit(l0, l1, h, n) > 0;
        if (g_vaVerbose) bot_log("vault: land probe %.1f m: %s y %.2f (top %.2f, from %.2f) normal y %.2f", d, got ? "hit" : "none", got ? h[1] : 0, top, pos[1], got ? n[1] : 0);
        if (got && h[1] < top - 0.3f && n[1] > 0.6f) { best = h[1]; land[0] = l0[0]; land[1] = h[1]; land[2] = l0[2]; }
    }
    if (best < -1e8f) {   // no floor below the top behind it: a ledge / platform - climb up onto it (BF4's "vault up")
        float u0[3] = {pos[0] + dx * (wall + 0.6f), top + 0.5f, pos[2] + dz * (wall + 0.6f)}, u1[3] = {u0[0], top - 0.4f, u0[2]};
        float c0[3] = {u0[0], top + 0.15f, u0[2]}, c1[3] = {u0[0], top + 1.9f, u0[2]};
        if (ray_hit(u0, u1, h, n) > 0 && n[1] > 0.6f && fabsf(h[1] - top) < 0.4f && ray_hit(c0, c1, h + 0, n) <= 0) {
            ray_hit(u0, u1, h, n);
            best = h[1]; land[0] = u0[0]; land[1] = h[1]; land[2] = u0[2];
            if (g_vaVerbose) bot_log("vault: climbs up onto it (floor %.2f)", best);
        }
    }
    if (best < -1e8f) { g_vaWhy = "no floor behind it"; return 0; }   // no floor behind it (or it is a step up onto a platform - walking handles that)
    g_vaP0[i][0] = pos[0]; g_vaP0[i][1] = pos[1]; g_vaP0[i][2] = pos[2];
    g_vaP1[i][0] = land[0]; g_vaP1[i][1] = land[1] + 0.05f; g_vaP1[i][2] = land[2];
    g_vaTop[i] = top + 0.35f;
    return 1;
}
// Each frame of an assisted vault: the physics character along up - over - down.
static void vault_carry(int i, char *so)
{
    float t = (float)(H->frame - g_vaAt[i]) / VA_FRAMES, *q = soldier_phys_pos(so);
    if (!q || t < 0 || t > 1) return;
    float *a = g_vaP0[i], *b = g_vaP1[i], f = t < 0.35f ? 0 : t > 0.8f ? 1 : (t - 0.35f) / 0.45f, y;
    if (t < 0.35f) y = a[1] + (g_vaTop[i] - a[1]) * (t / 0.35f);
    else if (t < 0.8f) y = g_vaTop[i];
    else y = g_vaTop[i] + (b[1] - g_vaTop[i]) * ((t - 0.8f) / 0.2f);
    q[0] = a[0] + (b[0] - a[0]) * f; q[1] = y; q[2] = a[2] + (b[2] - a[2]) * f;
}

static unsigned g_roadUntil[MAX_BOTS]; static unsigned char *g_streetMask;   // road mode (street cells only)
static int g_pathN[MAX_BOTS];
static NavGrid *g_nav;          // the grid for this level (complete or being built)
static int g_navBuilding;
static int g_navNothing;        // navbuild found nothing to build over (TDM / Obliteration, nobody alive): scouts may spawn
static float g_stopNear[MAX_BOTS];   // goto stop distance override (0 = the usual 2 m)
static unsigned char g_gliding[MAX_BOTS];   // falling / under its chute (fall_tick): no stuck handling in the air
static void steer_bot(int i, BotDrive *d)
{
    char *so = player_soldier(H->bots[i]);
    if (!so) { d->fwd = d->turn = d->strafe = 0; return; }
    float pos[3], fw[3];
    if (!safe_read(so + OFF_SOLDIER_POS, pos, 12) || !safe_read(so + OFF_SOLDIER_FORWARD, fw, 12)) return;
    float tx = d->tx, tz = d->tz, stop = 2.0f;
    if (d->mode == 2) {
        char *t = find_player_by_name(d->follow), *ts = t ? player_soldier(t) : NULL;
        float tp[3];
        if (!ts || !safe_read((char *)ts + OFF_SOLDIER_POS, tp, 12)) { d->fwd = d->turn = 0; return; }
        tx = tp[0]; tz = tp[2]; stop = 3.0f;
    }
    float ty = NAN;   // goto: the planner picks the goal's level (a far goal is not at our height)
    if (d->mode == 3) ty = NAN;
    if ((d->mode == 1 || d->mode == 3) && !isnan(g_driveTy[i])) ty = g_driveTy[i];   // (a goal with a known level: a Rush panel inside a bunker, not its roof)
    if (d->mode == 2) { char *t = find_player_by_name(d->follow), *ts = t ? player_soldier(t) : NULL; float tp[3]; if (ts && safe_read((char *)ts + OFF_SOLDIER_POS, tp, 12)) ty = tp[1]; }
    float fdx = tx - pos[0], fdz = tz - pos[2], dist = sqrtf(fdx * fdx + fdz * fdz);   // to the real target (stop rule)
    float wx, wz; int last;
    if (g_directGoal[i] && d->mode == 1) { wx = tx; wz = tz; last = 1; }   // (the last metres to a Rush panel: straight on, no route - BF3)
    else route_point(i, pos, tx, ty, tz, &wx, &wz, &last);
    float dx = wx - pos[0], dz = wz - pos[2];
    (void)fw;
    float yaw;
    if (!safe_read(so + OFF_SOLDIER_YAW, &yaw, 4) || !isfinite(yaw)) return;
    // The soldier's yaw lives in [-2pi, 0]: +turn lowers it and wraps from -2pi to 0, but -turn raising it STOPS at 0
    // (no wrap - verified 2026-11-04; it froze the bot facing one way). So steer in that range without wrapping:
    // a turn that would cross 0 goes the long way round instead (~10 rad/s, under 0.7 s for a full circle).
    while (yaw > 0) yaw -= 6.2831853f;
    while (yaw < -6.2831853f) yaw += 6.2831853f;
    d->yaw = yaw; d->yawOk = 1;
    float want = atan2f(dx, dz);
    while (want > 0) want -= 6.2831853f;
    while (want < -6.2831853f) want += 6.2831853f;
    want = seam_pick(want, yaw);
    float err = want - yaw;              // no wrap_pi on purpose
    if (err > 0 && yaw > -0.05f) err -= 6.2831853f;   // pinned at 0 and wanting more: go round the other way
    else if (err > 3.14159265f) err -= 6.2831853f;     // more than half a turn up: down instead (down wraps -2pi -> 0; up stops at 0) -
                                                        //  it turned 5 rad the long way and overshot, round and round, by an M-COM (11:15)
    if (H->frame % 180 == 0) bot_log("steer: bot %d dist %.1f yaw %.2f want %.2f err %.2f fwd %.1f turn %.2f", i, dist, yaw, want, err, d->fwd, d->turn);
    if (d->mode == 3) stop = 4.0f;   // objective: stand inside the capture radius
    if ((d->mode == 1 || d->mode == 3) && g_stopNear[i]) stop = g_stopNear[i];   // (a medic walks right up to the body)
    if (dist < stop) { d->fwd = 0; d->turn = 0; d->sprint = 0; if (d->mode == 1) { d->mode = 0; bot_log("goto: bot %d arrived (%.1f m)", i, dist); } return; }
    float t = TURN_SIGN * err * 0.25f;   // ~10 rad/s at 1.0: 0.25 x err closes the error in ~0.4 s
    d->turn = t > 1 ? 1 : t < -1 ? -1 : t;
    float a = fabsf(err);
    // Never 0 while it has to turn: a soldier left standing goes idle - its yaw reads 0 and turn input does nothing
    // until it moves again (2026-11-04: stood 2 min holding turn -0.35 with yaw stuck at 0.00).
    d->fwd = a < 0.6f ? 1.0f : a < 1.2f ? 0.5f : 0.3f;
    d->sprint = dist > 10.0f && a < 0.35f;   // far and on course: sprint (like a player catching up)
    if (g_gliding[i]) { d->sprint = 0; return; }   // in the air: no stuck / vault handling
    // Stuck while pushing forward (BF3 stuck_jump): < 0.6 m in 1 s -> jump; forward stays held through the vault.
    // Still stuck at the same spot after a jump (too tall to vault - the server snaps it back): sidestep round it for
    // 1.2 s, alternating sides, turned 60 deg away from the target so it actually goes round.
    if (g_directGoal[i] && H->frame < d->backUntil) { d->fwd = -1.0f; d->strafe = 0; d->turn = 0; d->sprint = 0; return; }   // (panel: back off, then aside)
    if (H->frame < d->sideUntil) { d->strafe = d->side; d->fwd = g_directGoal[i] ? 0.0f : 0.6f; d->turn = 0; d->sprint = 0; return; }
    d->strafe = 0;
    if (g_directGoal[i] && d->mode == 1 && dist < 3.5f) {   // the last metres to a Rush panel: walk AT it whichever way it faces (forward +
        // strafe) - turning while walking orbited the spot 2 m out for 20 s (Wavebreaker 11:17); still turning to face it
        float ux = dx / (dist + 1e-3f), uz = dz / (dist + 1e-3f), f = ux * sinf(yaw) + uz * cosf(yaw), r = ux * cosf(yaw) - uz * sinf(yaw);
        d->fwd = f; d->strafe = r; d->sprint = 0; t = TURN_SIGN * err * 0.6f; d->turn = t > 1 ? 1 : t < -1 ? -1 : t;
        {   // no closer in 1.5 s (pressed into a wall's corner a foot to one side - Paracel 11:29, 22 s at 1.4 m): BF3's "blocked short of
            // it" - a step aside (alternating sides; every 2nd time back off first), then in again from there
            static float bestD[MAX_BOTS]; static unsigned bestAt[MAX_BOTS]; static unsigned char tries[MAX_BOTS];
            if (H->frame - bestAt[i] > 5 * 60) { bestD[i] = dist; bestAt[i] = H->frame; tries[i] = 0; }   // (a new approach)
            if (dist < bestD[i] - 0.15f) { bestD[i] = dist; bestAt[i] = H->frame; }
            else if (H->frame - bestAt[i] > 90) {
                tries[i]++; bestAt[i] = H->frame; bestD[i] = dist;
                d->side = (tries[i] & 1) ? -1.0f : 1.0f; d->sideUntil = H->frame + 40;
                if (!(tries[i] & 1)) d->backUntil = H->frame + 24;
                bot_log("steer: bot %d gets no closer %.1f m from its panel spot - steps %s%s", i, dist, d->side > 0 ? "right" : "left", (tries[i] & 1) ? "" : " (backs off first)");
            }
        }
        static unsigned shown[MAX_BOTS]; if (H->frame - shown[i] > 120) { shown[i] = H->frame; bot_log("steer: bot %d straight in %.1f m - fwd %.2f strafe %.2f", i, dist, f, r); }
        return;
    }
    // Vault like a player: back off 0.5 s, then sprint at it and jump on arrival (a standing jump gets snapped back -
    // the client shows the vault animation, the server never starts the vault).
    if (H->frame < d->backUntil) { d->fwd = -1.0f; d->sprint = 0; d->turn = 0; return; }
    if (H->frame < d->vaultUntil) { d->fwd = 1.0f; d->sprint = 0; d->turn = 0; return; }
    if (d->fwd < 0.5f) { d->progAt = H->frame; d->px = pos[0]; d->pz = pos[2]; return; }
    float moved = sqrtf((pos[0] - d->px) * (pos[0] - d->px) + (pos[2] - d->pz) * (pos[2] - d->pz));
    if (moved > 0.6f) { d->progAt = H->frame; d->px = pos[0]; d->pz = pos[2]; }
    else if (H->frame - d->progAt > 60) {
        float fromLast = sqrtf((pos[0] - d->sx) * (pos[0] - d->sx) + (pos[2] - d->sz) * (pos[2] - d->sz));
        d->stuckN = fromLast < 2.0f ? d->stuckN + 1 : 1;
        if (d->stuckN == 2 && H->frame >= g_roadUntil[i]) { g_roadUntil[i] = H->frame + 60 * 60; g_pathN[i] = 0; bot_log("stuck: bot %d stuck twice here - walks the roads for 60 s", i); }
        d->sx = pos[0]; d->sz = pos[2]; d->progAt = H->frame; d->px = pos[0]; d->pz = pos[2];
        float yw = atan2f(dx, dz);   // the way it is trying to go (the waypoint), not where the body happens to face
        if (d->stuckN <= 2 && vault_plan(i, pos, yw)) {   // vault it (carried over, see vault_carry)
            g_vaAt[i] = H->frame;
            d->vaultUntil = H->frame + VA_FRAMES;
            d->jumpStart = H->frame; d->jumpUntil = H->frame + 12;   // the jump press: the clients play the vault
            bot_log("stuck: bot %d vaults (obstacle top %.1f m up, lands %.1f m on, %.1f m down)", i, g_vaTop[i] - 0.35f - pos[1],
                    sqrtf((g_vaP1[i][0] - pos[0]) * (g_vaP1[i][0] - pos[0]) + (g_vaP1[i][2] - pos[2]) * (g_vaP1[i][2] - pos[2])), pos[1] - g_vaP1[i][1]);
        } else {
            d->jumpStart = d->jumpUntil = 0;
            d->side = (d->stuckN & 1) ? -1.0f : 1.0f;
            d->sideUntil = H->frame + 72;
            bot_log("stuck: bot %d still stuck after a jump (x%d) - sidesteps %s (no vault: %s)", i, d->stuckN, d->side > 0 ? "right" : "left", d->stuckN <= 2 ? g_vaWhy : "tried twice");
            if (d->stuckN >= 2 && g_nav && !g_navBuilding) {   // BF3 on_bot_stuck: the links it keeps walking into blocked for 3 min, routed round
                // (the user, 2026-11-05 Golmud Rush: the grid's rays miss the train in the gully - a follower re-planned through it for 30 s+)
                int nb = nav_block_towards(g_nav, pos[0], pos[1], pos[2], pos[0] + dx, pos[2] + dz);
                if (nb) { g_pathN[i] = 0; bot_log("path: bot %d stuck at (%.1f, %.1f) - blocked %d link(s) that way, routes round", i, pos[0], pos[2], nb); }
            }
        }
    }
}

// actscan <bot#> [from] [to]: holds each action index 0.5 s, then 2.5 s released; logs the height rise (jump / vault) per action.
static int g_scanBot = -1, g_scanAct, g_scanTo; static unsigned g_scanAt; static float g_scanY0, g_scanYMax;
static void actscan_tick(void)
{
    if (g_scanBot < 0 || g_scanBot >= H->botCount) return;
    BotDrive *d = DRIVE(g_scanBot);
    char *so = player_soldier(H->bots[g_scanBot]);
    float p[3] = {0};
    if (so) safe_read(so + OFF_SOLDIER_POS, p, 12);
    unsigned t = H->frame - g_scanAt;
    if (t == 0) { g_scanY0 = g_scanYMax = p[1]; d->on = 1; d->mode = 0; d->fwd = d->strafe = d->turn = 0; d->nact = 1; d->act[0] = g_scanAct;
                  bot_log("actscan: action %d held", g_scanAct); }
    if (p[1] > g_scanYMax) g_scanYMax = p[1];
    if (t == 30) d->nact = 0;   // released after 0.5 s
    if (t == 180) {
        bot_log("actscan: action %d -> height rise %.2f m%s", g_scanAct, g_scanYMax - g_scanY0, g_scanYMax - g_scanY0 > 0.4f ? "  <== JUMP?" : "");
        if (++g_scanAct > g_scanTo) { bot_log("actscan: done"); g_scanBot = -1; return; }
        g_scanAt = H->frame;
    }
}

// sprintscan <bot#>: every input hash in the map (index >= 11, digital) held while walking; logs speed vs a baseline.
static char g_ssOn[24] = "hq";   // where scan respawns go: "hq" or a squad mate's name
static uint32_t g_ssHash[80]; static int g_ssN, g_ssK = -1, g_ssBot; static unsigned g_ssAt, g_ssRespawnAt; static float g_ssP0[2], g_ssBase;
static void cmd_spawnfull(const char *args);
static void cmd_kill(const char *args);
static void sprintscan_tick(void)
{
    if (g_ssK < 0 || g_ssBot >= H->botCount) return;
    BotDrive *d = DRIVE(g_ssBot);
    char arg[16];
    char arg2[40];
    snprintf(arg2, sizeof arg2, "%d %s", g_ssBot, g_ssOn);
    (void)arg;
#define arg arg2
    if (g_ssRespawnAt) {   // recovering from an input that detached the soldier from its controls
        if (H->frame < g_ssRespawnAt) return;
        if (!player_soldier(H->bots[g_ssBot])) { cmd_spawnfull(arg); g_ssRespawnAt = H->frame + 180; return; }
        g_ssRespawnAt = 0; g_ssAt = H->frame + 1; return;   // alive again: next input from t = 0
    }
#undef arg
    char *so = player_soldier(H->bots[g_ssBot]);
    float p[3] = {0};
    if (so) safe_read(so + OFF_SOLDIER_POS, p, 12);
    unsigned t = H->frame - g_ssAt;
    if (0) bot_log("sprintscan dbg: k %d t %u soldier %p ctrl %llx pos %.1f %.1f fwd %.1f turn %.2f nact %d inj %d", g_ssK, t, so,
                (unsigned long long)rd64((char *)H->bots[g_ssBot] + 0x14e8), p[0], p[2], d->fwd, d->turn, d->nact, g_inject[g_ssBot].n);
    d->on = 1; d->mode = 0; d->strafe = 0;
    if (t == 0) { d->fwd = 1; d->turn = 0; d->nact = 0; g_inject[g_ssBot].n = 0; }
    if (t == 10) { g_ssP0[0] = p[0]; g_ssP0[1] = p[2]; }
    if (t == 70) {   // baseline over 60 frames, then the test input
        g_ssBase = sqrtf((p[0] - g_ssP0[0]) * (p[0] - g_ssP0[0]) + (p[2] - g_ssP0[1]) * (p[2] - g_ssP0[1]));
        g_inject[g_ssBot].hash[0] = g_ssHash[g_ssK]; g_inject[g_ssBot].val[0] = 1.0f; g_inject[g_ssBot].n = 1;
    }
    if (t == 80) { g_ssP0[0] = p[0]; g_ssP0[1] = p[2]; }
    if (t == 140 && !rd64((char *)H->bots[g_ssBot] + 0x14e8)   /* OFF_PLAYER_CTRL */) {
        bot_log("sprintscan: %08x  DETACHED the soldier from its controls (player +0x14e8 = 0) - respawning", g_ssHash[g_ssK]);
        g_inject[g_ssBot].n = 0;
        char ka[8]; snprintf(ka, sizeof ka, "%d", g_ssBot); cmd_kill(ka);
        g_ssRespawnAt = H->frame + 240;
        if (++g_ssK >= g_ssN) { g_ssK = -1; bot_log("sprintscan: done"); }
        return;
    }
    if (t == 140) {
        float m = sqrtf((p[0] - g_ssP0[0]) * (p[0] - g_ssP0[0]) + (p[2] - g_ssP0[1]) * (p[2] - g_ssP0[1]));
        bot_log("sprintscan: %08x  base %.2f m/s  with %.2f m/s  ratio %.2f%s", g_ssHash[g_ssK], g_ssBase, m, g_ssBase > 0.3f ? m / g_ssBase : 0,
                g_ssBase > 1.5f && m > g_ssBase * 1.25f ? "   <== FASTER" : g_ssBase < 1.5f ? "   (baseline blocked)" : "");
        g_inject[g_ssBot].n = 0; d->fwd = 0; d->turn = 0;
        if (g_ssBase < 1.5f) {   // couldn't even walk before the test input: fresh soldier on the squad mate, then go on
            char ka[8]; snprintf(ka, sizeof ka, "%d", g_ssBot); cmd_kill(ka);
            g_ssRespawnAt = H->frame + 240;
            if (++g_ssK >= g_ssN) { g_ssK = -1; bot_log("sprintscan: done"); }
            return;
        }
    }
    // reset the stance / weapon an input may have changed, then flip 180 (positive turn wraps; ~5 rad/s at 0.5)
    if (t == 142) { d->nact = 1; d->act[0] = ACT_JUMP; }
    if (t == 146) d->nact = 0;
    if (t == 150) { d->nact = 1; d->act[0] = ACT_PRIMARY; }
    if (t == 154) d->nact = 0;
    if (t == 158) d->turn = 0.5f;
    if (t == 196) d->turn = 0;
    if (t == 210) {
        if (++g_ssK >= g_ssN) { g_ssK = -1; d->fwd = d->turn = 0; bot_log("sprintscan: done"); return; }
        g_ssAt = H->frame + 1;   // next frame is t = 0 (was H->frame: t = 0 was skipped, the bot never walked again)
    }
}

// BF3 lead_point: a moving target is led by its speed over the bullet's flight time + the aim lag. A player's position on the
// server moves in steps (network updates every few frames): its speed is measured between real changes, over the time they took.
// Horizontal only on foot. Bullet drop: BF3's defaults for an unknown gun (600 m/s, 15 m/s^2 - BF4's weapon ballistics are not
// read yet).
#define BULLET_SPEED     600.0f
#define BULLET_GRAVITY   15.0f
#define AIM_LAG_SECONDS  0.15f
static void *g_leadWho[MAX_BOTS]; static unsigned g_leadAt[MAX_BOTS]; static float g_leadPos[MAX_BOTS][3], g_leadVel[MAX_BOTS][3];
static void lead_point(int i, void *who, const float *tp, float dist, float *out)
{
    unsigned now = H->frame;
    if (g_leadWho[i] != who || now - g_leadAt[i] > 90) { g_leadWho[i] = who; memcpy(g_leadPos[i], tp, 12); memset(g_leadVel[i], 0, sizeof g_leadVel[i]); g_leadAt[i] = now; }
    else if (now != g_leadAt[i]) {
        float mx = tp[0] - g_leadPos[i][0], mz = tp[2] - g_leadPos[i][2], dt = (now - g_leadAt[i]) / 60.0f;
        if (mx * mx + mz * mz > 0.0004f) {
            for (int k = 0; k < 3; k += 2) { float v = (tp[k] - g_leadPos[i][k]) / dt; if (fabsf(v) > 45.0f) v = g_leadVel[i][k]; g_leadVel[i][k] = 0.5f * g_leadVel[i][k] + 0.5f * v; }
            memcpy(g_leadPos[i], tp, 12); g_leadAt[i] = now;
        } else if (dt > 1.0f) { g_leadVel[i][0] = g_leadVel[i][1] = g_leadVel[i][2] = 0; g_leadAt[i] = now; }   // really standing still
    }
    float t = dist / BULLET_SPEED + AIM_LAG_SECONDS;
    out[0] = tp[0] + g_leadVel[i][0] * t; out[1] = tp[1]; out[2] = tp[2] + g_leadVel[i][2] * t;
}
// Aim: face a player's chest (yaw via the turn input like steering, pitch via the injected pitch input) or hold a pitch.
static int g_aimPtOn[MAX_BOTS]; static float g_aimPt[MAX_BOTS][3];   // aim at this point instead (1 plain, 2 revive: the body, 3 a Rush guard facing out)
static void aim_tick(int i, BotDrive *d)
{
    g_pitchCmdOn[i] = 0;
    if (!d->aimOn) return;
    char *so = player_soldier(H->bots[i]);
    float pos[3], yaw, pitch;
    if (!so || !safe_read(so + OFF_SOLDIER_POS, pos, 12) || !safe_read(so + OFF_SOLDIER_YAW, &yaw, 4) || !safe_read(so + OFF_SOLDIER_PITCH, &pitch, 4)) return;
    float want = d->aimPitch;
    if (d->aimAt[0] || g_aimPtOn[i]) {
        float tp[3], up = 1.2f;
        if (g_aimPtOn[i]) { tp[0] = g_aimPt[i][0]; tp[1] = g_aimPt[i][1]; tp[2] = g_aimPt[i][2]; up = 0.2f; }
        else {
            char *t = find_player_by_name(d->aimAt), *ts = t ? player_soldier(t) : NULL;
            if (!ts || !safe_read((char *)ts + OFF_SOLDIER_POS, tp, 12)) return;
            {   // BF3 aim height by the target's stance: a crouched / prone body is that much lower (bots could not hit the user lying prone)
                int pose = (int)rd32(ts + OFF_SOLDIER_POSE);
                up = pose == 2 ? 0.35f : pose == 1 ? 0.85f : 1.2f;
            }
            {   // BF3: lead a moving target, and the bullet drop over the distance
                float hd = sqrtf((tp[0] - pos[0]) * (tp[0] - pos[0]) + (tp[2] - pos[2]) * (tp[2] - pos[2])), lp[3], tf = hd / BULLET_SPEED;
                lead_point(i, t, tp, hd, lp); tp[0] = lp[0]; tp[2] = lp[2];
                up += 0.5f * BULLET_GRAVITY * tf * tf;
            }
        }
        float dx = tp[0] - pos[0], dz = tp[2] - pos[2], dy = (tp[1] + up) - (pos[1] + 1.6f);   // their chest (a body: the ground) from our eyes
        want = PITCH_UP * atan2f(dy, sqrtf(dx * dx + dz * dz));
        if (g_aimPtOn[i] == 2) want = -1.2f;   // reviving: BF3's REVIVE_PITCH, ~70 degrees down at the body
        // yaw: same rules as steer_bot (range -2pi..0, never cross 0 upward)
        while (yaw > 0) yaw -= 6.2831853f;
        while (yaw < -6.2831853f) yaw += 6.2831853f;
        float wy = atan2f(dx, dz);
        while (wy > 0) wy -= 6.2831853f;
        while (wy < -6.2831853f) wy += 6.2831853f;
        wy = seam_pick(wy, yaw);
        float err = wy - yaw;
        if (err > 0 && yaw > -0.05f) err -= 6.2831853f;
        else if (err > 3.14159265f) err -= 6.2831853f;   // (as steer_bot)
        float tt = TURN_SIGN * err * 0.25f;
        d->turn = tt > 1 ? 1 : tt < -1 ? -1 : tt;
    }
    float pe = want - pitch, pc = PITCH_SIGN * pe * 0.2f;   // ~12 rad/s at 1.0
    g_pitchCmd[i] = pc > 1 ? 1 : pc < -1 ? -1 : pc;
    g_pitchCmdOn[i] = 1;
}

static unsigned char g_hold[MAX_BOTS];
static unsigned char g_fightCrouch[MAX_BOTS];
static int g_perchK[MAX_BOTS];
static unsigned g_trace[MAX_BOTS];   // "trace <bot#> [frames]": position every frame (vault research)
static void drive_bots(void)
{
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        if (H->frame < g_trace[i]) { char *so = player_soldier(H->bots[i]); float q[3] = {0, 0, 0};
            if (so) safe_read(so + OFF_SOLDIER_POS, q, 12);
            bot_log("trace %d: %.2f %.2f %.2f fwd %.1f sprint %d jump %d back %d", i, q[0], q[1], q[2], d->fwd, d->sprint,
                    H->frame >= d->jumpStart && H->frame < d->jumpUntil, H->frame < d->backUntil); }
        char *pp = bot_pp(i);
        if (!d->on || !pp || rd64(pp) != (uint64_t)H->bots[i]) continue;   // only engine-made bots (pp+0 = the player)
        if (d->mode && !d->enemy) steer_bot(i, d);
        if (H->frame - g_vaAt[i] <= VA_FRAMES) { char *so = player_soldier(H->bots[i]); if (so) vault_carry(i, so); if (H->frame - g_vaAt[i] == VA_FRAMES) g_pathN[i] = 0; }   // (then re-plan from where it landed)
        aim_tick(i, d);
        float fwd = d->fwd;
        if (H->frame < d->nudgeUntil) fwd = 0.5f;   // just spawned: a short step makes clients show the body
        heading_tick(i, d, fwd);
        int nact = 0, acts[5];
        for (int k = 0; k < d->nact && k < 5; k++) if (d->act[k] != ACT_PRONE || !g_prone[i]) acts[nact++] = d->act[k];
        if (g_prone[i] && nact < 5) acts[nact++] = ACT_PRONE;   // BF4 bots: prone is HELD (tested 2026-11-04 - released, it stands up); not BF3's toggle
        if (H->frame >= d->jumpStart && H->frame < d->jumpUntil && nact < 5) acts[nact++] = ACT_JUMP;
        if (d->mode && d->sprint && fwd > 0.9f && nact < 5 && !g_prone[i]) acts[nact++] = ACT_SPRINT;   // (a sprint stands a prone soldier up)
        if (g_hold[i] && d->mode == 3 && fwd == 0 && nact < 5 && g_perchK[i] < 0 && !g_prone[i]) acts[nact++] = ACT_CROUCH;   // (a perched Recon stands)
        if (d->enemy && g_fightCrouch[i] && nact < 5 && !g_prone[i]) acts[nact++] = ACT_CROUCH;   // a Recon fights from low   // holding its spot at the flag: crouched
        *(float *)(pp + PP_TIMER) = 1000.0f;
        *(float *)(pp + PP_FORWARD) = fwd;
        *(float *)(pp + PP_STRAFE) = d->strafe;   // (steer_bot sets it while sidestepping)
        *(float *)(pp + PP_TURN) = d->turn;
        *(int *)(pp + PP_NACT) = nact;
        for (int k = 0; k < nact; k++) *(int *)(pp + PP_ACTS + 4 * k) = acts[k];
    }
}

// ---- Bot classes: the team kit list is [Assault, Engineer, Support, Recon] (both teams, checked on Golmud) ----
#define BOT_CLASS(i) (*(unsigned char *)(H->reserved + 3584 + (i)))
static const char *const kClassName[4] = {"Assault", "Engineer", "Support", "Recon"};
#define RVA_RNG_RANGE 0x00780490   // int rand_range(rng, lo, hi) - the kit pick is the pseudo customizer's first call
typedef int (*RngRange_t)(void *rng, int lo, int hi);
// A seed for which the customizer's first draw (the kit index, 0..n-1) comes out as `want`.
static uint32_t seed_for_kit(int want, int n)
{
    static uint32_t base = 0x2468ace;
    for (int k = 0; k < 4096; k++) {
        uint32_t tmp[4] = {base + (uint32_t)k * 7919u, 0, 0, 0};
        uint32_t keep = tmp[0];
        if (((RngRange_t)EXE(RVA_RNG_RANGE))(tmp, 0, n - 1) == want) { base = keep + 104729u; return keep; }
    }
    return 0;
}
// Does the bot's kit carry an item whose asset name contains `what`? Returns the gadget action that selects it (13 for kit
// slot entry 2, 14 for entry 5), 0 if not carried.
// The class's own gadgets (BF3's bots had their class kit): DICE's pseudo customizer picks random items from the kit's lists
// (a Medic came out with two M320s - no med bag, no defib; it never picks the defib). After it, the gadget slots (kit slot
// entries 2 and 5) are set from the kit asset's item lists (fb arrays inside the kit asset, item +0x10 = name; the Assault
// kit's gadgets are at +0x130). Layout = the user's own Assault kit (2026-11-04): entry 2 = defib (his key 3; on a bot input
// 33ebbc17 takes it out), entry 5 = med bag (input 33ebbc16 takes it out and throws it).
// Bots have every item unlocked (BF3's bots used any kit item): ServerPlayer vt+0x48 = isUnlocked(player, id) - DICE's
// pseudo players fail it for all but the defaults (the customizer never picked a defib; a defib put in a slot never worked).
// Each bot player gets a copy of the ServerPlayer vtable whose slot 0x48 is "mov al,1; ret". Copy + stub live in
// VirtualAlloc'd memory kept in the host block (+464), so a core reload never leaves a bot pointing into a freed DLL.
#define VT_PLAYER_UNLOCKED 0x48
#define BOT_VT (*(char **)(H->reserved + 464))
static void bot_unlock_all(char *pl)
{
    char *vt = (char *)rd64(pl);
    if (!vt) return;
    if (!BOT_VT) {
        char *m = VirtualAlloc(NULL, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!m || !safe_read(vt - 0x100, m, 0x1100)) return;   // (vt[-1] = the RTTI locator: dynamic casts read it)
        char *stub = m + 0x1800;
        stub[0] = (char)0xb0; stub[1] = 1; stub[2] = (char)0xc3;   // mov al, 1; ret
        *(char **)(m + 0x100 + VT_PLAYER_UNLOCKED) = stub;
        BOT_VT = m;
        bot_log("unlock: bot vtable copy at %p (from %p)", m + 0x100, vt);
    }
    if (vt != BOT_VT + 0x100) *(char **)pl = BOT_VT + 0x100;
}
static void *kit_find_item(char *kit, const char *what)
{
    for (int o = 0; o < 0x600; o += 8) {
        char *arr = (char *)rd64(kit + o);
        if ((uint64_t)arr < 0x10000000ull || ((uint64_t)arr & 7)) continue;
        int cnt = (int)rd32(arr - 4);
        if (cnt <= 0 || cnt > 200) continue;
        for (int q = 0; q < cnt; q++) {
            uint64_t it = rd64(arr + q * 8), nm = it > 0x10000 && !(it & 7) ? rd64((void *)(it + 0x10)) : 0;
            char str[72] = "";
            if (nm < 0x10000 || !safe_read((void *)nm, str, 71)) continue;
            str[71] = 0;
            if (strstr(str, what)) return (void *)it;
        }
    }
    return NULL;
}
static void kit_class_gadgets(char *pl, int cls)
{
    static const char *const want[4][2] = {{"/U_Defib", "/U_Medkit"}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}};   // Medic: med bag + defib
    char *kit = (char *)rd64(pl + 0x948), *comp = pl + rd32(EXE(0x02610c60));
    if (!kit || cls < 0 || cls > 3) return;
    const int entries[2] = {2, 5};
    for (int k = 0; k < 2; k++) {
        if (!want[cls][k]) continue;
        void *it = kit_find_item(kit, want[cls][k]);
        if (it) *(void **)(comp + 0x10 + entries[k] * 0xc0 + 0x10) = it;
        else bot_log("kit: no %s in this kit", want[cls][k]);
    }
}

static int kit_gadget_action(char *pl, const char *what);
// BF3's class gear (two gadget slots in BF4: kit slot entries 2 and 5), any patterns of a pair, in either slot:
// Medic med bag + defib (defib in entry 5: input 33ebbc17 takes it out), Engineer repair tool + an RPG-7 / SMAW (BF3's
// unguided launchers), Support ammo bag + claymore, Recon T-UGS + claymore. (A Pilot is an Engineer kit.)
static const char *const kClassGear[6][2][3] = {   // [4] = a Pilot (Engineer kit), [5] = an even-numbered Engineer (repairs)
    {{"/u_medkit", "medicpack", NULL}, {"/u_defib", NULL, NULL}},
    {{"/u_m15", NULL, NULL}, {"/u_rpg7", "/u_smaw", NULL}},          // Engineer: AT mines (BF3) + rockets
    {{"ammobag", "ammopack", NULL}, {"/u_claymore", NULL, NULL}},
    {{"/u_ugs", NULL, NULL}, {"/u_claymore", NULL, NULL}},
    {{"repairtool", NULL, NULL}, {"/u_rpg7", "/u_smaw", NULL}},      // Pilot: the repair tool for its vehicle + rockets
    {{"repairtool", NULL, NULL}, {"/u_rpg7", "/u_smaw", NULL}}};     // Engineer 2, 4, 6...: repairs + rockets (BF4 has 2 gadget slots, BF3 had 3)
static int gear_entry(char *pl, const char *const *pats)   // 13 = entry 2, 14 = entry 5, 0 = not carried
{
    for (int k = 0; k < 3 && pats[k]; k++) { int a = kit_gadget_action(pl, pats[k]); if (a) return a; }
    return 0;
}
static int class_gear_ok(char *pl, int cls)
{
    int a = gear_entry(pl, kClassGear[cls][0]), b = gear_entry(pl, kClassGear[cls][1]);
    if (cls == 0) return a == 13 && b == 14;   // (medic: the layout the revive inputs were verified with)
    return a && b && a != b;
}

static int kit_gadget_action(char *pl, const char *what)
{
    char *comp = pl + rd32(EXE(0x02610c60));
    const int entries[2] = {2, 5}, acts[2] = {13, 14};
    for (int k = 0; k < 2; k++) {
        uint64_t a = rd64(comp + 0x10 + entries[k] * 0xc0 + 0x10), n = a ? rd64((void *)(a + 0x10)) : 0;
        char str[80] = "";
        if (n && safe_read((void *)n, str, 79)) {
            str[79] = 0;
            for (char *c = str; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
            if (strstr(str, what)) return acts[k];
        }
    }
    return 0;
}

// ---- Spawning the way the engine's PseudoPlayer code does (0x25dba0): no human needed ----
// lvl = ctx->level (0xb96bb0), teams = lvl+0x1e0; blueprint = 0xb63f30(teams, team); kit list = [0xb64690(teams, team)+0x18];
// 0x25c950(rng, player, kitList) picks a kit + its unlocks and calls ServerPlayer::setCustomization (0xbd2290) - the soldier's
// look and loadout; spawn point = 0x25c580(rng, team). rng = a u32 seed (0x7804c0).
#define RVA_CTX_LEVEL         0x00b96bb0
#define OFF_LEVEL_TEAMS       0x1e0
#define RVA_TEAMS_BLUEPRINT   0x00b63f30
#define RVA_TEAMS_TEAMDATA    0x00b64690
#define RVA_PSEUDO_CUSTOMIZE  0x0025c950
#define RVA_PSEUDO_SPAWNPOINT 0x0025c580
typedef void *(*PtrInt_t)(void *a, int b);
static uint64_t current_level(void)
{
    char *ctx = (char *)rd64(EXE(RVA_GAME_CONTEXT));
    uint64_t lv = ctx ? (uint64_t)((PlayerGet_t)EXE(RVA_CTX_LEVEL))(ctx) : 0;
    if (!lv) return 0;
    // (2026-11-04 22:25: Titan's level object came at Siege's address - nothing saw a level change, Siege's freed capture points stayed
    //  in the list. The RCON level-load count and the map name make it unique.)
    long loads = 0, overs = 0; char code[48] = ""; chat_level_events(&loads, &overs); chat_level_code(code, sizeof code);
    uint64_t h = 1469598103934665603ull; for (const char *p = code; *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ull;
    return lv ^ ((uint64_t)loads << 48) ^ (h & 0xffff000000000000ull);
}
typedef void (*Customize_t)(void *rng, void *pl, void *kitList);
static uint32_t g_rng[4] = {0x1234567u};
static char *g_kitOkFor[MAX_BOTS];   // the player whose kit was rolled right (kept for spawn retries)
static void cmd_spawnfull(const char *args)
{
    int b = -1;
    char where[16] = "";
    sscanf(args, "%d %15s", &b, where);
    if (b < 0 || b >= H->botCount) { bot_log("spawnfull <bot#> [hq | <squad mate name>]  (hq = the spawn point this team's humans used)"); return; }
    char *pl = H->bots[b], *ext = player_ext(pl), nm[40];
    int team = player_team(pl);
    if (team != 1 && team != 2) { bot_log("spawnfull: bot has no team"); return; }
    if (player_soldier(pl)) { bot_log("spawnfull: %s is alive - kill it first", player_name(pl, nm, sizeof nm)); return; }
    char *ctx = (char *)rd64(EXE(RVA_GAME_CONTEXT));
    char *lvl = ctx ? ((PlayerGet_t)EXE(RVA_CTX_LEVEL))(ctx) : NULL;
    void *teams = lvl ? (void *)rd64(lvl + OFF_LEVEL_TEAMS) : NULL;
    if (!teams) { bot_log("spawnfull: no level / team data"); return; }
    if (!g_rng[0]) g_rng[0] = GetTickCount() | 1;
    int cls = BOT_CLASS(b);
    void *bp = ((PtrInt_t)EXE(RVA_TEAMS_BLUEPRINT))(teams, team);
    if (bp) ((PlayerPtr_t)EXE(RVA_PLAYER_SET_BLUEPRINT))(pl, bp);
    char *td = ((PtrInt_t)EXE(RVA_TEAMS_TEAMDATA))(teams, team);
    void *kits = td ? (void *)rd64(td + 0x18) : NULL;
    if (kits && cls < 4) {   // this bot's class: seed the customizer so its kit draw lands on the class's kit
        char **arr = (char **)rd64((char *)kits + 0x28);
        int n = arr ? (int)rd32((char *)arr - 4) : 0;
        uint32_t sd = n > cls ? seed_for_kit(cls, n) : 0;
        if (sd) g_rng[0] = sd;
    }
    bot_unlock_all(pl);
    int gearRow = cls;
    { char gn[40]; player_name(pl, gn, sizeof gn); if (strstr(gn, "Pilot")) gearRow = 4;
      else if (cls == 1) { const char *a = strstr(gn, " US"); if (!a) a = strstr(gn, " RU"); int num = a ? atoi(a + 3) : 0; if (num >= 2 && num % 2 == 0) gearRow = 5; } }
    int keepKit = cls < 4 && g_kitOkFor[b] == pl && class_gear_ok(pl, gearRow);   // (a retry: the kit rolled last time is still right)
    if (kits && !keepKit) ((Customize_t)EXE(RVA_PSEUDO_CUSTOMIZE))(g_rng, pl, kits);
    if (kits && cls < 4 && !keepKit) {   // the class's BF3 gear: re-roll until the customizer itself picked both (a kit slot written by hand
        // changes only the slot - the soldier is built from the customizer's own list, 2026-11-04)
        int ok = 0, tries = 0;
        char **arr = (char **)rd64((char *)kits + 0x28); int n = arr ? (int)rd32((char *)arr - 4) : 0;
        for (; tries < 1500; tries++) {
            if ((ok = class_gear_ok(pl, gearRow))) break;
            uint32_t sd = n > cls ? seed_for_kit(cls, n) : 0;
            g_rng[0] = sd ? sd : g_rng[0] * 1103515245u + 12345u;
            ((Customize_t)EXE(RVA_PSEUDO_CUSTOMIZE))(g_rng, pl, kits);
        }
        bot_log("kit: %s %s after %d re-roll(s)", gearRow == 4 ? "Pilot" : gearRow == 5 ? "Engineer (repair)" : kClassName[cls], ok ? "has its gear" : "did NOT get its gear", tries);
        g_kitOkFor[b] = ok ? pl : NULL;
    }
    void *onSoldier = NULL;
    if (where[0] && strcmp(where, "hq")) {   // spawnfull <bot#> <player>: on that squad mate (as a human's "spawn on player")
        char *pls[128], tmp[40];
        int n = all_players(pls, 128);
        if (where[0] == '@') { int m = atoi(where + 1); if (m >= 0 && m < H->botCount) onSoldier = player_soldier(H->bots[m]); }   // @<bot#>
        else for (int k = 0; k < n; k++) if (!_stricmp(player_name(pls[k], tmp, sizeof tmp), where)) onSoldier = player_soldier(pls[k]);
        if (!onSoldier) { bot_log("spawnfull: '%s' is not alive / not found", where); return; }
    }
    void *sp = NULL;
    if (LEARNED->level && LEARNED->level != current_level()) { bot_log("spawnfull: the learned spawn points were from another level - forgotten"); memset(LEARNED, 0, sizeof *LEARNED); }
    if (!strcmp(where, "hq") && LEARNED->spawnEnt[team] && rd64((void *)LEARNED->spawnEnt[team]) == LEARNED->spawnVt[team]) sp = (void *)LEARNED->spawnEnt[team];
    if (!sp) sp = ((PtrInt_t)EXE(RVA_PSEUDO_SPAWNPOINT))(g_rng, team);
    unsigned char sel = sp ? ((ExtPtr_t)EXE(RVA_EXT_SELECT_SPAWN))(ext, sp) : 0;
    if (onSoldier) ((ExtPtr_t)EXE(0x0025e0b0))(ext, onSoldier);   // Ext::setSpawnOnPlayer(ext, squad mate's soldier)
    typedef unsigned char (*ExtOnly_t)(void *ext);
    // 0x25fd80 = the human deploy path: honours "spawn on player" (ext+0x48) / vehicle (+0x50), else the spawn point
    unsigned char r = onSoldier ? ((ExtOnly_t)EXE(0x0025fd80))(ext) : ((ExtBool_t)EXE(RVA_EXT_REQUEST_SPAWN))(ext, 1);
    if (player_soldier(pl)) { BotDrive *dd = DRIVE(b); dd->on = 1; dd->nudgeUntil = H->frame + 20; dd->yawOk = 0; }
    {   char *kn = (char *)rd64(pl + 0x948), str[64] = "";
        uint64_t nn = kn ? rd64(kn + 0x10) : 0;
        if (nn) safe_read((void *)nn, str, 63);
        str[63] = 0;
        bot_log("spawnfull: %s is a %s (%s)", player_name(pl, nm, sizeof nm), cls < 4 ? kClassName[cls] : "random class", str); }
    bot_log("spawnfull: %s team %d blueprint %p kitlist %p kit now %llx spawnpoint %p (select %d) -> requestSpawn %d, soldier %p",
            player_name(pl, nm, sizeof nm), team, bp, kits, (unsigned long long)rd64(pl + 0x948), sp, sel, r, player_soldier(pl));
}

// ---- Players made by the engine's PseudoPlayerManager (they get a body; hand-made players stay invisible ghosts) ----
#define RVA_PSEUDO_ADD       0x00248f20   // bool PseudoPlayerManager::addPlayer(mgr, bool spectator)
#define OFF_PSEUDO_LIST      0x18         // mgr: vector<PseudoPlayer*> begin / end (+0x20); PseudoPlayer +0 = ServerPlayer*
// Settings (pointer -> value slot) of the PseudoPlayer system
#define RVA_SET_SUICIDE_DELAY 0x02671398  // float, default 60 s
#define RVA_SET_SUICIDE_RATE  0x026713a0  // float, default 10 s (they blow themselves up)
#define RVA_SET_SPAWNCOUNT    0x02671370  // int: the manager keeps this many of its own (keep 0 - BotMod adds them)
static int set_team(char *pl, int team);
typedef unsigned char (*PseudoAdd_t)(void *mgr, unsigned char spectator);
typedef void (*PmSetName_t)(void *pm, void *pl, const char *name);
static void pseudo_settings(void)
{
    float *d = (float *)rd64(EXE(RVA_SET_SUICIDE_DELAY)), *r = (float *)rd64(EXE(RVA_SET_SUICIDE_RATE));
    if (d && r && (*r != -1.0f || *d < 1e8f)) { *r = -1.0f; *d = 1e9f; bot_log("pseudo: suicide timers off"); }
    // Bots' bullets did NO damage: with AllowClientSideDamageArbitration (settings [0x265d6c8] +0x63) a hit needs the shooter's
    // client to confirm it, and bots have no client (BF3 had the same: its fix exempted bot shooters only). Off here = the
    // server judges every hit (humans too). VERIFIED 2026-11-04: bots hurt the user after this.
    char *dsettings = (char *)rd64(EXE(0x0265d6c8));
    if (dsettings && dsettings[0x63]) { dsettings[0x63] = 0; bot_log("damage: client-side damage arbitration off (bot bullets count)"); }
    float *rd = (float *)rd64(EXE(0x02671390));   // PseudoPlayer.RespawnDelay: BotMod spawns its bots itself (the engine's own
    if (rd && *rd < 1e8f) { *rd = 1e9f; bot_log("pseudo: engine respawn off (BotMod spawns)"); }   //  picks random points, vehicles)
}
// ---- Roster names: squads of five, one of each class (the user, 2026-11-04 - BF4 squads hold 5, so unlike BF3 the Pilot
// is in the squad): set 1 = "[BOT] Medic US", "[BOT] Engineer US", "[BOT] Support US", "[BOT] Recon US", "[BOT] Pilot US",
// set 2 = the same with " 2", ... Slot k: role k % 5, set k / 5 + 1. A Pilot carries the Engineer kit. Team 1 = US, 2 = RU. ----
static const char *kRoleNames[5] = {"Medic", "Engineer", "Support", "Recon", "Pilot"};   // BF4 kits: Assault (the medic), Engineer, Support, Recon
static const char *team_side(int team) { return team == 1 ? "US" : team == 2 ? "RU" : "?"; }
#define ROSTER_ROLE(t) (((int *)(H->reserved + 480))[(t) == 2])   // rostermode: the team's one role + 1 (1..5), 0 = the mix (a fresh host block)
static int roster_role(int team) { int r = ROSTER_ROLE(team); return r >= 1 && r <= 5 ? r - 1 : -1; }
static int g_nameTeam;   // (the team roster_class / roster_is_pilot are asked about - set by roster_name / roster_ordinal callers)
static int roster_is_pilot(int k) { int r = roster_role(g_nameTeam); return r >= 0 ? r == 4 : k % 5 == 4; }
static int roster_class(int k) { int r = roster_role(g_nameTeam); if (r < 0) r = k % 5; return r == 4 ? 1 : r; }   // kit index: 0 Assault 1 Engineer 2 Support 3 Recon
static int roster_set(int k) { return roster_role(g_nameTeam) >= 0 ? k / 5 + 1 : k / 5 + 1; }
static void roster_name(int team, int k, char *out, int n)
{
    const char *side = team_side(team);
    int rr = roster_role(team);
    if (rr >= 0) { if (k == 0) snprintf(out, n, "[BOT] %s %s", kRoleNames[rr], side); else snprintf(out, n, "[BOT] %s %s %d", kRoleNames[rr], side, k + 1); return; }   // one role: "Recon US", "Recon US 2" ...
    if (k < 5) snprintf(out, n, "[BOT] %s %s", kRoleNames[k % 5], side);
    else snprintf(out, n, "[BOT] %s %s %d", kRoleNames[k % 5], side, k / 5 + 1);
}
static int name_team(const char *nm, const char **after)
{
    static const struct { const char *w; int t; } k[] = {{" US", 1}, {" RU", 2}};
    for (unsigned q = 0; q < sizeof k / sizeof k[0]; q++) {
        const char *x = strstr(nm, k[q].w);
        if (x && (x[strlen(k[q].w)] == 0 || x[strlen(k[q].w)] == ' ')) { if (after) *after = x + strlen(k[q].w); return k[q].t; }
    }
    if (after) *after = NULL;
    return 0;
}
// Position of a bot in its team's roster (from its name), -1 if it is not a roster bot; *team = the team its name says.
static int roster_ordinal(const char *nm, int *team)
{
    const char *after = NULL;
    int t = name_team(nm, &after);
    if (team) *team = t;
    if (!t || strncmp(nm, "[BOT] ", 6)) return -1;
    int num = atoi(after);
    g_nameTeam = t;
    int rr = roster_role(t);
    if (rr >= 0) return strstr(nm, kRoleNames[rr]) ? (num > 1 ? num - 1 : 0) : 1000;   // one role: any other role is over the count (goes)
    for (int r = 0; r < 5; r++) if (strstr(nm, kRoleNames[r])) return r + 5 * (num > 1 ? num - 1 : 0);
    return -1;
}

static void cmd_addp(const char *args)
{
    char nameBuf[32] = "";
    int team = 0;
    snprintf(nameBuf, sizeof nameBuf, "%.23s", args);   // "<name...> [team]": the last word is the team if it is 1 or 2
    for (char *e = nameBuf + strlen(nameBuf); e > nameBuf && e[-1] == ' '; ) *--e = 0;
    {   char *sp = strrchr(nameBuf, ' ');
        if (sp && (!strcmp(sp + 1, "1") || !strcmp(sp + 1, "2"))) { team = sp[1] - '0'; *sp = 0; } }
    if (!g_pseudoMgr) { bot_log("addp: PseudoPlayerManager not seen yet (wait a frame)"); return; }
    if (H->botCount >= MAX_BOTS) { bot_log("addp: bot limit"); return; }
    pseudo_settings();
    char **b0 = (char **)rd64((char *)g_pseudoMgr + OFF_PSEUDO_LIST), **e0 = (char **)rd64((char *)g_pseudoMgr + OFF_PSEUDO_LIST + 8);
    int before = (int)(e0 - b0);
    int *spawnCount = (int *)rd64(EXE(RVA_SET_SPAWNCOUNT));
    if (spawnCount) *spawnCount = before + 1;   // the manager trims its list to SpawnCount every update - keep ours
    unsigned char ok = ((PseudoAdd_t)EXE(RVA_PSEUDO_ADD))(g_pseudoMgr, 0);
    char **b = (char **)rd64((char *)g_pseudoMgr + OFF_PSEUDO_LIST), **e = (char **)rd64((char *)g_pseudoMgr + OFF_PSEUDO_LIST + 8);
    if (!ok || e - b <= before) { bot_log("addp: addPlayer failed (%d)", ok); if (spawnCount) *spawnCount = before; return; }
    char *pp = (char *)rd64(e - 1), *pl = (char *)rd64(pp);
    if (!nameBuf[0]) snprintf(nameBuf, sizeof nameBuf, "BOT_%02d", H->botCount + 1);
    // NOT setPlayerName (0xbc6420): it also appends the player to the manager's player list - addPlayer already did, and a
    // player listed twice crashed the server 2 s later (2026-11-04). Rename in place: the eastl name buffer if it fits.
    // eastl string::assign(str, begin, end) (0x14000f6b0, what setPlayerName uses on player +0x18): grows the buffer with the
    // engine's own allocator - the default name's buffer holds 11 characters, "[BOT] Engineer US 2" does not fit
    ((void (*)(void *, const char *, const char *))EXE(0x0000f6b0))(pl + OFF_PLAYER_NAME, nameBuf, nameBuf + strlen(nameBuf));
    snprintf(pl + OFF_PLAYER_ONLINE_NAME, 0x18, "%s", nameBuf);
    int i = H->botCount++;
    H->bots[i] = pl;
    H->botInput[i] = (void *)rd64(pl + OFF_PLAYER_INPUT);
    if (team == 1 || team == 2) set_team(pl, team);
    {   int rk = roster_ordinal(nameBuf, NULL);   // (also sets g_nameTeam for roster_class)
        if (rk >= 0 && rk < 1000) BOT_CLASS(i) = (unsigned char)roster_class(rk);   // the class its roster name says
        else { int same = 0;   // console bots: roster order per team: Assault, Engineer, Support, Recon, ...
            for (int k = 0; k < i; k++) if (player_team(H->bots[k]) == team) same++;
            BOT_CLASS(i) = (unsigned char)(same % 4); } }
    bot_log("addp: bot %d is a %s,", i, kClassName[BOT_CLASS(i)]);
    bot_log("addp: bot %d '%s' = engine pseudo player %p (player %p, input %p), team %d", i, nameBuf, pp, pl, H->botInput[i], team);
}

// ---- snap / snapdiff: copy an object + every object it points to (1 level), then diff floats against a second copy ----
#define SNAP_ROOT 0x3000
#define SNAP_CHILD 0x400
#define SNAP_MAXCH 3000
typedef struct Snap { char *root; int n; char *ptr[SNAP_MAXCH]; unsigned char *mem; } Snap;
static Snap g_snap[2];
static void snap_take(int k, char *root)
{
    Snap *S = &g_snap[k];
    if (!S->mem) S->mem = malloc(SNAP_ROOT + SNAP_MAXCH * SNAP_CHILD);
    if (k == 0) {   // the child list is fixed by snap A so B compares the same objects
        S->root = root; S->n = 0;
        unsigned char tmp[SNAP_ROOT];
        if (!safe_read(root, tmp, SNAP_ROOT)) memset(tmp, 0, SNAP_ROOT);
        for (int o = 0; o + 8 <= SNAP_ROOT && S->n < SNAP_MAXCH; o += 8) {
            uint64_t v = *(uint64_t *)(tmp + o);
            if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7)) continue;
            int dup = 0;
            for (int j = 0; j < S->n; j++) if (S->ptr[j] == (char *)v) { dup = 1; break; }
            if (!dup) S->ptr[S->n++] = (char *)v;
        }
        int first = S->n;   // second level: what the first-level objects point to
        for (int c = 0; c < first && S->n < SNAP_MAXCH; c++) {
            unsigned char cb[SNAP_CHILD];
            if (!safe_read(S->ptr[c], cb, SNAP_CHILD)) continue;
            for (int o = 0; o + 8 <= SNAP_CHILD && S->n < SNAP_MAXCH; o += 8) {
                uint64_t v = *(uint64_t *)(cb + o);
                if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7) || (v >= 0x140000000ull && v < 0x143200000ull)) continue;
                int dup = 0;
                for (int j = 0; j < S->n; j++) if (S->ptr[j] == (char *)v) { dup = 1; break; }
                if (!dup) S->ptr[S->n++] = (char *)v;
            }
        }
    } else { g_snap[1].root = g_snap[0].root; g_snap[1].n = g_snap[0].n; memcpy(g_snap[1].ptr, g_snap[0].ptr, sizeof g_snap[0].ptr); }
    if (!safe_read(S->root, S->mem, SNAP_ROOT)) memset(S->mem, 0, SNAP_ROOT);
    for (int j = 0; j < S->n; j++) if (!safe_read(S->ptr[j], S->mem + SNAP_ROOT + j * SNAP_CHILD, SNAP_CHILD)) memset(S->mem + SNAP_ROOT + j * SNAP_CHILD, 0xCC, SNAP_CHILD);
    bot_log("snap %c: %p + %d child object(s)", 'A' + k, S->root, S->n);
}
static void snap_diff(float lo, float hi)
{
    Snap *A = &g_snap[0], *B = &g_snap[1];
    if (!A->mem || !B->mem) { bot_log("snapdiff: take snap a and b first"); return; }
    int shown = 0;
    for (int j = -1; j < A->n && shown < 60; j++) {
        unsigned char *a = j < 0 ? A->mem : A->mem + SNAP_ROOT + j * SNAP_CHILD, *b = j < 0 ? B->mem : B->mem + SNAP_ROOT + j * SNAP_CHILD;
        int len = j < 0 ? SNAP_ROOT : SNAP_CHILD;
        for (int o = 0; o + 4 <= len; o += 4) {
            float x = *(float *)(a + o), y = *(float *)(b + o);
            if (!isfinite(x) || !isfinite(y) || x == y || fabsf(x) > 7 || fabsf(y) > 7) continue;
            float d = wrap_pi(y - x);
            if (fabsf(d) >= lo && fabsf(d) <= hi) {
                bot_log("  %s+%03x (%p): %.3f -> %.3f  d %.3f", j < 0 ? "root" : "child", o, j < 0 ? A->root + o : A->ptr[j] + o, x, y, d);
                shown++;
            }
        }
    }
    bot_log("snapdiff: %d hit(s) with |delta| %.2f..%.2f", shown, lo, hi);
}

// snapfind <value> [tol] [a|b]: floats equal to value (or value +- 2pi) in a snapshot
static void snap_find(float v, float tol, int k)
{
    Snap *S = &g_snap[k];
    if (!S->mem) { bot_log("snapfind: no snapshot"); return; }
    int shown = 0;
    for (int j = -1; j < S->n && shown < 60; j++) {
        unsigned char *m = j < 0 ? S->mem : S->mem + SNAP_ROOT + j * SNAP_CHILD;
        int len = j < 0 ? SNAP_ROOT : SNAP_CHILD;
        for (int o = 0; o + 4 <= len; o += 4) {
            float x = *(float *)(m + o);
            if (!isfinite(x)) continue;
            if (fabsf(x - v) < tol || fabsf(x - v - 6.2831853f) < tol || fabsf(x - v + 6.2831853f) < tol) {
                bot_log("  %s+%03x (%p) = %.4f", j < 0 ? "root" : "child", o, (j < 0 ? S->root : S->ptr[j]) + o, x);
                shown++;
            }
        }
    }
    bot_log("snapfind %.3f: %d hit(s)", v, shown);
}

// ---- Physics raycast (found 2026-11-04): 0xb31c90(caster = [0x2bc2bf0], const char *name, int mode, Vec4 *from, Vec4 *to,
// Hit *hits, int maxHits, int mask, int flags, ExcludeList *ex) -> hit count. Hit = 0x40 bytes: +0 position (vec4),
// +0x10 normal (vec4), +0x20 physics body. Engine callers use mask 8 / flags 0x14 (soldier code) or 0xffff / 0x14 (vault).
#define RVA_RAYCAST       0x00b31c90
#define RVA_RAYCASTER     0x02c71ad0   // the SERVER caster ([0x2bc2bf0] is the client one - NULL on a server)
typedef struct RayHit { float pos[4], nrm[4]; void *body; int mat; int a, b, c; char pad[0x40 - 0x30]; } RayHit;
typedef int (*Raycast_t)(void *caster, const char *name, int mode, const float *from, const float *to, RayHit *hits, int max,
                         int mask, int flags, void *exclude);
static RayHit g_lastHit;   // the nearest hit of the last ray_hit (material research)
static int g_rayMask = 8, g_rayFlags = 0x14;   // (vault_plan uses 0xffff, the engine's vault mask: HESCOs and props are not in 8)
// Nearest hit between a and b: returns 1 and the hit point / normal, 0 = clear.
static int ray_hit(const float *a, const float *b, float *hit, float *nrm)
{
    void *caster = (void *)rd64(EXE(RVA_RAYCASTER));
    if (!caster) return 0;
    float from[4] __attribute__((aligned(16))) = {a[0], a[1], a[2], 1}, to[4] __attribute__((aligned(16))) = {b[0], b[1], b[2], 1};
    RayHit hits[5] __attribute__((aligned(16)));
    memset(hits, 0, sizeof hits);
    for (int k = 0; k < 5; k++) { hits[k].a = -1; hits[k].b = -1; }
    void *ex[4] = {0, 0, 0, 0};   // empty exclude list (eastl vector begin / end / capacity / allocator)
    // The name must outlive the core: the engine keeps the pointer (a string in BotModCore.dll crashed the server after a
    // hot reload, 2026-11-04) - so pass one of the exe's own: "VaultComponent::rayCast".
    int n = ((Raycast_t)EXE(RVA_RAYCAST))(caster, (const char *)EXE(0x01deab18), 0, from, to, hits, 5, g_rayMask, g_rayFlags, ex);
    if (n <= 0) return 0;
    int best = -1; float bd = 1e30f;
    for (int k = 0; k < n && k < 5; k++) {
        float dx = hits[k].pos[0] - a[0], dy = hits[k].pos[1] - a[1], dz = hits[k].pos[2] - a[2], dd = dx * dx + dy * dy + dz * dz;
        if (dd < bd) { bd = dd; best = k; }
    }
    if (hit) memcpy(hit, hits[best].pos, 12);
    if (nrm) memcpy(nrm, hits[best].nrm, 12);
    memcpy(&g_lastHit, &hits[best], sizeof g_lastHit);
    return n;
}

// ---- Navigation grid (BF3 nav.c, unchanged): built from ray_hit, incrementally, saved per level ----
#define NAV_RAYS_PER_FRAME 4000
#define NAV_MS_PER_FRAME   4.0
static uint64_t g_navLevel;     // current_level() it belongs to
static char g_navName[48];
static int nav_ray(const float *a, const float *b, float *hit, float *nrm) { return ray_hit(a, b, hit, nrm) > 0; }
static uint64_t current_level(void);
static void nav_name_for_level(char *out, int n)
{
    {   char lv[64] = "", md[64] = "";   // BF3: "<level>_<mode>" (Conquest and Rush caches of one map differ)
        chat_level_code(lv, sizeof lv); chat_game_mode(md, sizeof md);
        if (lv[0] && md[0]) { snprintf(out, n, "%s_%s", lv, md); return; } }
    // no level name yet: name the grid after the capture points' layout (stable per map)
    float sx = 0, sz = 0; int k = 0;
    for (int i = 0; i < g_flagN; i++) { float f[3]; if (safe_read(g_flag[i] + 0x140, f, 12) && (f[0] != 0 || f[2] != 0)) { sx += f[0]; sz += f[2]; k++; } }
    snprintf(out, n, "flags%d_%d_%d", k, k ? (int)(sx / k) : 0, k ? (int)(sz / k) : 0);
}
// (nav2: grids with water - the builder's rays use flags 0x10, which stop at the water surface; 0x14 went through it. Found on
// Paracel 2026-11-04: the sea at y 127.4 = a body with vtable +0x203aa90; BF3's hit classifier marks such hits NAV_WATER.)
#define VT_WATER_BODY 0x0203aa90
static void nav_path_file(char *out, int n) { snprintf(out, n, "BotMod_nav5_%s.bin", g_navName); }   // (nav5: the stair re-check keeps the climb links - it had removed them all)   // (nav3, 2026-11-05: headroom also checked upward; nav4: ledges up to 1.9 m climbable back up)
static int nav_ray_build(const float *a, const float *b, float *hit, float *nrm) { int kf = g_rayFlags, r; g_rayFlags = 0x10; r = ray_hit(a, b, hit, nrm) > 0; g_rayFlags = kf; return r; }
static int nav_hit_class(void) { return g_lastHit.body && rd64(g_lastHit.body) == (uint64_t)EXE(VT_WATER_BODY) ? NAV_HIT_WATER : 0; }
static void cmd_navbuild(const char *args);
static void survey_free(void);
static int flag_pos(int k, float *p);
// Ladders (found by the vehicle scan, vscan_worker): ServerLadderComponent (+0x1fd2ef0, found 2026-11-04 from its TypeInfo name) - as in BF3 it sits in the
// component list of a ServerStaticModelEntity (+0x1fe71c0): comp +8 -> list -> [0] = the entity; its world transform at +0x1b0
// (right, up, forward, position).
#define VT_LADDER_COMP    0x01fd2ef0
#define VT_STATIC_MODEL   0x01fe71c0
#define MAX_LADDERS 64
static char *volatile g_ladScan[MAX_LADDERS]; static volatile LONG g_ladScanN = -1;
// Deployed ammo boxes / medkits: ServerSupplySphereEntity (+0x1d73d70; BF3's supply sphere): position +0x140, the gadget's unlock
// asset +0x108 (name "...Medicpack..." / "...Ammo..."). Found by the same scan.
#define VT_SUPPLY_SPHERE  0x01d73d70
#define MAX_PACKS 64
static char *volatile g_packScan[MAX_PACKS]; static volatile LONG g_packScanN = -1;
// Rush (2026-11-05): ServerInteractionEntity (+0x1d8f240) - an M-COM is an arm / defuse pair 0x210 apart whose data (+0x30) has the
// local offset (0, 1.2, -0.22) at +0x50; +0xd8 = 7 while that half is live (4 otherwise). The M-COM itself: the
// "cratemilitary_01_obl" static models (ServerStaticModelEntity, mesh at [[+0x30]+0x98]+0x10; transform +0x1b0, forward +0x1d0,
// position +0x1e0), allocated right after their pair. Found by the same scan (static models filtered by mesh name in the worker).
#define VT_INTERACTION 0x01d8f240
#define MAX_RUSH_OBJ 256
static char *volatile g_intScan[MAX_RUSH_OBJ], *volatile g_crateScan[MAX_RUSH_OBJ]; static volatile LONG g_intScanN = -1, g_crateScanN = -1;
#define VT_TRACK_PLAYER 0x01d8f890   // ServerTrackPlayerEntity: Obliteration's bomb tracker (+0x250 the bomb's position - VERIFIED 2026-11-05 with the user on Siege)
#define MAX_TRACK 16
#define VT_SERVER_WEAPON 0x01fd2440   // ServerWeapon: vehicle guns; world matrix at +0x40 (forward row +0x60, position +0x70) follows the turret / barrel
#define MAX_VWEAPONS 512
static char *volatile g_vwScan[MAX_VWEAPONS]; static volatile LONG g_vwScanN = -1;
static char *volatile g_trackScan[MAX_TRACK]; static volatile LONG g_trackScanN = -1;
#define MAX_BOMB_MODELS 48   // obliterationbomb_01 static models: one per possible bomb spot / target / parked copy; the bomb on the ground is the one
static char *volatile g_bombModelScan[MAX_BOMB_MODELS]; static volatile LONG g_bombModelScanN = -1;   //  with flags +0x18 bit 0x10 (world position +0x240)
// ---- After a grid is ready (BF3 nav_stairfix / hullfix / doorfix ticks, once a grid, a few hundred rays a tick): the stair
// re-check (false staircase links up wall faces out, escalator tops / drops back, staircases up added, rail tops not walkable),
// then BotMod\BotMod_navlinks.txt "<level> x y z x y z" (links forced by hand between neighbouring cells - a staircase the checks
// miss), the hull check (water links through solid geometry cut) and the doorway re-check (doorway links a body does not fit
// through removed). Any change: the grid is saved at once and every bot plans its route again. ----
static unsigned g_replanAt;   // routes planned before this frame are planned again
static void nav_save_now(void) { char path[96]; nav_path_file(path, sizeof path); bot_log("nav: %s %s", path, nav_save(g_nav, path) ? "saved" : "SAVE FAILED"); }
static void nav_post_tick(void)
{
    static unsigned stairDone, hullDone, doorDone; static int doorTotal, hullTotal;
    NavGrid *g = g_nav;
    if (!g || g_navBuilding || g->phase != 2) return;
    char *lvl = g_navName;
    if (stairDone != g->serial) {
        int removed = 0;
        if (!nav_fix_stairs_step(g, nav_ray_build, 1500, &removed)) return;
        stairDone = g->serial;
        int restored = nav_stairs_restored(), rails = nav_rails_removed(), added = nav_stairs_added(), ok = 0, bad = 0;
        bot_log("nav: stair re-check on %s done - %d false staircase link(s) (wall faces) removed, %d drop(s) (escalator tops ...) restored, "
                "%d staircase(s) up added, %d rail / wall top(s) no longer walkable", lvl, removed, restored, added, rails);
        char dir[MAX_PATH], path[MAX_PATH + 40], line[200], lv[64]; float a[3], b[3];
        GetModuleFileNameA(NULL, dir, sizeof dir); *strrchr(dir, 92) = 0; char *up = strrchr(dir, 92); if (up) *up = 0;
        snprintf(path, sizeof path, "%s%cBotMod%cBotMod_navlinks.txt", dir, 92, 92);
        FILE *f = fopen(path, "r");
        if (f) {
            while (fgets(line, sizeof line, f))
                if (line[0] != '#' && sscanf(line, "%63s %f %f %f %f %f %f", lv, &a[0], &a[1], &a[2], &b[0], &b[1], &b[2]) == 7 && (!_stricmp(lv, lvl) || !_strnicmp(lv, lvl, strlen(lv)))) {
                    if (nav_force_link(g, a, b)) ok++; else bad++;
                }
            fclose(f);
        }
        if (ok || bad) bot_log("nav: %d link(s) from BotMod_navlinks.txt on %s%s", ok, lvl, bad ? " (some not neighbouring cells - skipped)" : "");
        if (removed || restored || rails || added || ok) { nav_save_now(); g_replanAt = H->frame; }
        return;
    }
    if (hullDone != g->serial && 0) {   // (OFF in BF4: its grids stop rays at the water surface - the "walkable above" test fired on stacked water
        int cut = 0;                     //  layers and Hammerhead lost 343k water links / gained 162k, 2026-11-04 19:48 - grid rebuilt)
        if (!nav_fix_hull_step(g, nav_ray, 400, &cut)) { hullTotal += cut; return; }
        hullDone = g->serial; cut += hullTotal; hullTotal = 0;
        int back = nav_hull_restored();
        bot_log("nav: hull check on %s done - %d water link(s) through solid geometry cut, %d clear one(s) linked again", lvl, cut, back);
        if (cut || back) { nav_save_now(); g_replanAt = H->frame; }
        return;
    }
    if (doorDone != g->serial) {
        int cut = 0;
        if (!nav_fix_doors_step(g, nav_ray_build, 600, &cut)) { doorTotal += cut; return; }
        doorDone = g->serial; cut += doorTotal; doorTotal = 0;
        bot_log("nav: doorway re-check on %s done - %d doorway link(s) a body does not fit through removed", lvl, cut);
        if (cut) { nav_save_now(); g_replanAt = H->frame; }
    }
}
// ---- Ladders (BF3 find_ladders + ladders_link): per ladder its foot (the walkable node beside it at the base) and its top exit (the
// highest walkable node 1.5-25 m above the base within 1.5 m of the ladder line, either side) -> a one-way nav link foot -> top. ----
typedef struct Ladder { float foot[3], top[3], fwd[3], pos[3]; int link; } Ladder;
// Links are OFF (2026-11-04): the BF4 ladder entity's transform is the model origin (Hammerhead: 10 m under the dock deck), its bounds
// (BF3: +0x70 / +0x80) are unset (FLT_MAX), so foot / top are a guess - wrong links walk bots into walls. "ladderlinks 1" to try.
static int g_ladderLinks;
static Ladder g_ladders[MAX_LADDERS]; static int g_ladderCount; static unsigned g_ladderFor;
static int cell_nodes_near(float x, float z, float ylo, float yhi, int highest, float *out)   // a walkable node of the cell at (x, z) with ylo < h < yhi
{
    int c = nav_cell_index(g_nav, x, z); if (c < 0) return 0;
    int best = -1;
    for (int l = 0; l < NAV_LAYERS; l++) { int nd = c * NAV_LAYERS + l; float hh = g_nav->height[nd];
        if (!(g_nav->flags[nd] & NAV_WALKABLE) || !g_nav->edges[nd] || hh <= ylo || hh >= yhi) continue;
        if (best < 0 || (highest ? hh > g_nav->height[best] : hh < g_nav->height[best])) best = nd; }
    if (best < 0) return 0;
    nav_node_pos(g_nav, best, out); return 1;
}
static void ladders_tick(void)
{
    if (!g_nav || g_navBuilding || g_nav->phase != 2 || g_ladderFor == g_nav->serial) return;
    LONG n = InterlockedCompareExchange(&g_ladScanN, -2, -2);
    if (n < 0) return;   // (no scan of this level yet)
    InterlockedExchange(&g_ladScanN, -2);   // taken: the worker posts the next scan
    g_ladderFor = g_nav->serial; g_ladderCount = 0;
    int odd = 0;
    for (int k = 0; k < n && g_ladderCount < MAX_LADDERS; k++) {
        char *comp = g_ladScan[k], *list, *ent; float m[16];
        if (rd64(comp) != (uint64_t)EXE(VT_LADDER_COMP) || !(list = (char *)rd64(comp + 8)) || !(ent = (char *)rd64(list)) || rd64(ent) != (uint64_t)EXE(VT_STATIC_MODEL) || !safe_read(ent + 0x1b0, m, 64)) { odd++; continue; }
        Ladder *L = &g_ladders[g_ladderCount]; float base = m[13];
        memcpy(L->pos, m + 12, 12); memcpy(L->fwd, m + 8, 12);
        int ok = 0;
        for (int side = -1; side <= 1 && !ok; side += 2)   // the foot: walkable ground at the base 0.6-1.2 m out on one side
            for (float out = 0.6f; out <= 1.21f && !ok; out += 0.3f)
                ok = cell_nodes_near(m[12] + m[8] * side * out, m[14] + m[10] * side * out, base - 1.5f, base + 1.0f, 0, L->foot);
        int top = 0;
        for (float out = -1.5f; out <= 1.51f; out += 0.5f) {   // the top: the highest walkable node 1.5-25 m up along the ladder's line
            float t[3];
            if (cell_nodes_near(m[12] + m[8] * out, m[14] + m[10] * out, base + 1.5f, base + 25.0f, 1, t) && (!top || t[1] > L->top[1])) { memcpy(L->top, t, 12); top = 1; }
        }
        if (!ok || !top) {
            if (odd++ < 6) {
                bot_log("ladders: ladder at (%.1f, %.1f, %.1f) fwd (%.2f %.2f %.2f) up (%.2f %.2f %.2f) - %s", m[12], m[13], m[14], m[8], m[9], m[10], m[4], m[5], m[6], !ok ? "no ground at its foot" : "no top found");
                for (int dz = -1; dz <= 1; dz++) for (int dx = -1; dx <= 1; dx++) {   // (the grid's layers round it)
                    int c = nav_cell_index(g_nav, m[12] + dx * g_nav->cell, m[14] + dz * g_nav->cell); if (c < 0) continue;
                    char line[200]; int o = snprintf(line, sizeof line, "ladders:   cell %+d %+d:", dx, dz);
                    for (int l = 0; l < NAV_LAYERS; l++) { int nd = c * NAV_LAYERS + l; if (g_nav->flags[nd]) o += snprintf(line + o, sizeof line - o, " h%.1f f%02x e%02x", g_nav->height[nd], g_nav->flags[nd], g_nav->edges[nd]); }
                    bot_log("%s", line);
                }
            }
            continue;
        }
        L->link = g_ladderLinks ? nav_add_link(g_nav, L->foot, L->top, (L->top[1] - L->foot[1]) * 1.5f + 4.0f) : -1;   // (off: see g_ladderLinks)
        bot_log("ladders: #%d foot (%.1f, %.1f, %.1f) -> top (%.1f, %.1f, %.1f), %.1f m, facing (%.2f, %.2f)%s", g_ladderCount, L->foot[0], L->foot[1], L->foot[2],
                L->top[0], L->top[1], L->top[2], L->top[1] - L->foot[1], L->fwd[0], L->fwd[2], L->link < 0 ? " - NOT linked" : "");
        g_ladderCount++;
    }
    bot_log("ladders: %d ladder(s) on %s (%ld component(s) found, %d skipped)", g_ladderCount, g_navName, n, odd);
}
static void nav_tick(void)
{
    if (H->frame % 60 == 5 && g_flagN) {   // capture points of an old level (freed: no capture point vtable) are dropped
        int k2 = 0, gone = 0;
        for (int k = 0; k < g_flagN; k++) { if (rd64(g_flag[k]) == (uint64_t)EXE(0x01d71ba0)) g_flag[k2++] = g_flag[k]; else gone++; }
        if (gone) { g_flagN = k2; bot_log("flags: %d capture point(s) of an old level dropped - %d left", gone, g_flagN); }
    }
    nav_post_tick();
    ladders_tick();
    static uint64_t s_lvl; static unsigned s_lvlAt;
    if (s_lvl != current_level()) { s_lvl = current_level(); s_lvlAt = H->frame; g_flagN = 0; }   // new level: capture points are found again
    if (g_nav && g_navLevel != current_level()) { bot_log("nav: level changed - grid dropped"); survey_free(); nav_free(g_nav); g_nav = NULL; g_navBuilding = 0; }
    if (!g_nav) {   // (BF3: every level gets its grid) - load the saved one or build it, once the capture points are known
        static unsigned tryAt; static int flagsSeen;
        if (g_flagN != flagsSeen) { flagsSeen = g_flagN; tryAt = H->frame + 900; }   // the flag list settled 15 s ago (5 s caught half of Golmud's)
        if (g_flagN >= 2 && H->frame == tryAt) { bot_log("nav: new level - loading / building its grid"); cmd_navbuild(""); }
        else if (H->frame - s_lvlAt > 20 * 60 && (H->frame - s_lvlAt) % (15 * 60) == 0) cmd_navbuild("");   // (no capture points: build from the M-COMs / soldiers)
        return;
    }
    if (!g_navBuilding && H->frame % 60 == 7) { int back = nav_unblock_expired(g_nav, 0); if (back) bot_log("nav: %d link(s) blocked at stuck spots 3 minutes ago are open again", back); }   // (BF3)
    if (!g_navBuilding) {   // BF3 grid growth: 3+ live soldiers outside the grid for 10 s -> rebuilt over everyone (+150 m), at most twice a level
        static unsigned outSince, grows; static uint64_t growLevel;
        if (growLevel != current_level()) { growLevel = current_level(); grows = 0; }
        if (H->frame % 60 || H->frame - s_lvlAt < 60 * 60) return;   // (not while a level is still loading in: crash / half grids 18:46)
        for (int f = 0; f < g_flagN; f++) { float fp[3];   // a capture point found after the build lies outside it: build again (not counted)
            if (!flag_pos(f, fp)) continue;
            float gx = (fp[0] - g_nav->x0) / g_nav->cell, gz = (fp[2] - g_nav->z0) / g_nav->cell;
            if (gx < 0 || gz < 0 || gx >= g_nav->w || gz >= g_nav->h) { bot_log("nav: flag #%d is outside the %s grid - building it again", f, g_navName); cmd_navbuild("new"); return; }
        }
        if (grows >= 2) return;
        int out = 0; char *pl[128]; int n = all_players(pl, 128);
        for (int k = 0; k < n; k++) { char *so = player_soldier(pl[k]); float p[3];
            if (!so || !safe_read(so + OFF_SOLDIER_POS, p, 12)) continue;
            float gx = (p[0] - g_nav->x0) / g_nav->cell, gz = (p[2] - g_nav->z0) / g_nav->cell;
            if (gx < 0 || gz < 0 || gx >= g_nav->w || gz >= g_nav->h) out++; }
        if (out < 3) { outSince = 0; return; }
        if (!outSince) { outSince = H->frame; return; }
        if (H->frame - outSince < 10 * 60) return;
        outSince = 0; grows++;
        bot_log("nav: %d soldier(s) are outside the %s grid - building it bigger", out, g_navName);
        cmd_navbuild("new");
        return;
    }
    if (nav_build_step(g_nav, nav_ray_build, NAV_RAYS_PER_FRAME, NAV_MS_PER_FRAME)) {
        g_navBuilding = 0;
        char path[96]; nav_path_file(path, sizeof path);
        bot_log("nav: grid %s complete - %d x %d cells, %u rays, %.0f ms building; %s", g_navName, g_nav->w, g_nav->h, g_nav->raysCast,
                g_nav->buildMs, nav_save(g_nav, path) ? "saved" : "SAVE FAILED");
    } else if (H->frame % 300 == 0) bot_log("nav: building %s - phase %d, %u rays so far", g_navName, g_nav->phase, g_nav->raysCast);
}
static int g_mcomN; static float g_mcomPos[16][3]; static uint64_t g_rushLevel; static uint64_t current_level(void);
static int sane_pos(const float *p);
static void cmd_navbuild(const char *args)
{
    float margin = 150, cell = 2.0f;
    char w[16] = "";
    sscanf(args, "%15s", w);
    if (!strcmp(w, "load") || !strcmp(w, "")) {
        nav_name_for_level(g_navName, sizeof g_navName);
        char path[96]; nav_path_file(path, sizeof path);
        NavGrid *ng = nav_load(path);
        // (no other mode's grid, not even for its area - the user, 2026-11-05: each map AND mode gets its own build, like BF3)
        if (ng) { float y0 = 1e9f, y1 = -1e9f, f[3]; for (int i = 0; i < g_flagN; i++) if (safe_read(g_flag[i] + 0x140, f, 12) && (f[0] != 0 || f[2] != 0)) { y0 = fminf(y0, f[1]); y1 = fmaxf(y1, f[1]); }
                  if (y1 > y0 - 1) nav_set_probe_range(y1 + 300, y0 - 300);
                  if (g_nav) { survey_free(); nav_free(g_nav); } g_nav = ng; g_navBuilding = 0; g_navLevel = current_level(); bot_log("nav: loaded %s (%d x %d)", path, ng->w, ng->h); return; }
        if (!strcmp(w, "load")) { bot_log("nav: no %s yet - 'navbuild new' builds it", path); return; }
        // (no file: build it - over this mode's capture points / M-COMs and everyone on the map)
    }
    sscanf(args, "%*s %f", &margin);
    float x0 = 1e9f, z0 = 1e9f, x1 = -1e9f, z1 = -1e9f, y0 = 1e9f, y1 = -1e9f; int k = 0;
    for (int i = 0; i < g_flagN; i++) {
        float f[3];
        if (!safe_read(g_flag[i] + 0x140, f, 12) || (f[0] == 0 && f[2] == 0) || !isfinite(f[0]) || !isfinite(f[2]) || fabsf(f[0]) > 20000.0f || fabsf(f[2]) > 20000.0f) continue;   // (garbage during a level load: crash 18:42)
        x0 = fminf(x0, f[0]); x1 = fmaxf(x1, f[0]); z0 = fminf(z0, f[2]); z1 = fmaxf(z1, f[2]); y0 = fminf(y0, f[1]); y1 = fmaxf(y1, f[1]); k++;
    }
    for (int q = 0; q < g_mcomN && g_rushLevel == current_level(); q++) { float *m = g_mcomPos[q];   /* (this level's only: Golmud's grid was built at the last map's heights) */ if (!sane_pos(m)) continue; x0 = fminf(x0, m[0]); x1 = fmaxf(x1, m[0]); z0 = fminf(z0, m[2]); z1 = fmaxf(z1, m[2]); y0 = fminf(y0, m[1]); y1 = fmaxf(y1, m[1]); if (!k) k = -1; }
    {   // + every live soldier (HQs: on Paracel Storm several capture points have no +0x140 position yet - the grid missed
        // the user's HQ island, 2026-11-04)
        char *pl[128]; int n = all_players(pl, 128);
        for (int q = 0; q < n; q++) { char *so = player_soldier(pl[q]); float f[3];
            if (!so || !safe_read(so + OFF_SOLDIER_POS, f, 12) || (f[0] == 0 && f[2] == 0) || !isfinite(f[0]) || !isfinite(f[2]) || fabsf(f[0]) > 20000.0f || fabsf(f[2]) > 20000.0f) continue;
            if (f[0] < x0) x0 = f[0]; if (f[0] > x1) x1 = f[0]; if (f[2] < z0) z0 = f[2]; if (f[2] > z1) z1 = f[2]; if (!k) k = -1; }
    }
    if (!k) { g_navNothing = 1; bot_log("navbuild: no capture points, M-COMs or soldiers seen yet - one bot a side spawns to show the map"); return; }
    g_navNothing = 0;
    nav_name_for_level(g_navName, sizeof g_navName);
    if (y0 > y1) { y0 = -200.0f; y1 = 2200.0f; }   // (no capture point / M-COM heights - TDM: the whole height range)
    nav_set_probe_range(y1 + 300, y0 - 300);   // this level's heights (BF4 maps can sit far above BF3's -200..1200)
    if (g_nav) { survey_free(); nav_free(g_nav); }
    if (x1 - x0 > 8000.0f || z1 - z0 > 8000.0f) { bot_log("navbuild: %s area %.0f x %.0f m is too big - not built", g_navName, x1 - x0, z1 - z0); g_nav = NULL; g_navBuilding = 0; return; }
    g_nav = nav_create(g_navName, x0 - margin, z0 - margin, x1 + margin, z1 + margin, cell);
    if (g_nav && (!g_nav->height || !g_nav->flags || !g_nav->edges)) { bot_log("navbuild: %s - out of memory for the grid", g_navName); nav_free(g_nav); g_nav = NULL; }
    g_navBuilding = g_nav != NULL; g_navLevel = current_level();
    bot_log("navbuild: %s - %d flag(s), area %.0f..%.0f x %.0f..%.0f (+%.0f m), heights %.0f..%.0f, %.0f m cells: %s", g_navName, k, x0 - margin,
            x1 + margin, z0 - margin, z1 + margin, margin, y0 - 300, y1 + 300, cell, g_nav ? "building" : "nav_create FAILED");
}

// ---- World survey (BF3 drive_mask / mat_survey_tick / nav_mask_streets): once the walking grid is ready, the drivable
// nodes (nav_drive_mask), one ray down each for its ground material and 4 rays out at 0.8 m for a prop beside it (BF3: 6000
// rays a frame), cached in BotMod_mat2_<key>.bin; then the street classifier (a strip of one material, no kerb, 4-16 m
// across, 2x as long) marks the roads - nav_set_road_mask. BF4 ground material: ray hit +0x28 high 16 bits (VERIFIED with
// the user on Golmud 2026-11-04: road 0x7b10, grass 0x7c0f); a hit on the terrain body (vt +0x204ba80) counts as terrain
// (BF3's 0x40xx family: the kerb test skips bumpy dirt roads). Stored per node as terrain 0x4000 / other 0x2000 | an 8-bit
// id of the material. (BF3's paving / width / tree surveys feed vehicle driving - not ported yet.) ----
#define VT_TERRAIN_BODY 0x0204ba80
static unsigned char *g_driveMask, *g_roadMask, *g_nodeObst;
static unsigned short *g_nodeMat;
static unsigned g_surveyFor;   // grid serial surveyed
static int g_matCursor = -1;
extern int g_lastStreetNodes;
static unsigned short mat_code(void)
{
    unsigned m = (unsigned)g_lastHit.mat >> 16;
    if (!m) return 0;
    int terrain = g_lastHit.body && rd64(g_lastHit.body) == (uint64_t)EXE(VT_TERRAIN_BODY);
    unsigned id = (m * 2654435761u) >> 24; if (!id) id = 1;   // 8-bit id of the 16-bit material
    return (unsigned short)((terrain ? 0x4000 : 0x2000) | id);
}
static void mat_cache_path(char *out, int n) { snprintf(out, n, "BotMod_mat3_%s.bin", g_navName); }   // (mat3: for the nav2 grids)
static void taxi_free(void);
static unsigned char *g_treeDist; static unsigned g_treeFor; static int g_treeCursor = -1;
static void survey_free(void)
{
    nav_set_road_mask(NULL, NULL);
    free(g_driveMask); free(g_roadMask); free(g_nodeObst); free(g_nodeMat); free(g_streetMask); g_streetMask = NULL;
    taxi_free(); nav_set_tree_dist(NULL, NULL); g_treeFor = 0; g_treeCursor = -1;
    g_driveMask = g_roadMask = g_nodeObst = NULL; g_nodeMat = NULL; g_surveyFor = 0; g_matCursor = -1;
}
static void survey_roads(void)
{
    int n = g_nav->w * g_nav->h * NAV_LAYERS;
    free(g_roadMask); g_roadMask = malloc((size_t)n);
    if (!g_roadMask) return;
    memcpy(g_roadMask, g_driveMask, (size_t)n);
    nav_mask_streets(g_nav, g_roadMask, g_nodeMat);
    int c1 = 0, c2 = 0;
    for (int k = 0; k < n; k++) { if (g_roadMask[k] == 1) c1++; else if (g_roadMask[k] == 2) c2++; }
    nav_set_road_mask(g_nav, g_roadMask);
    free(g_streetMask); g_streetMask = malloc((size_t)n);
    if (g_streetMask) for (int k = 0; k < n; k++) g_streetMask[k] = g_roadMask[k] == 1 || g_roadMask[k] == 2;
    bot_log("survey: %s roads - %d street node(s) (%d middle, %d edge)", g_navName, g_lastStreetNodes, c1, c2);
}
static void survey_tick(void)
{
    if (!g_nav || g_navBuilding) return;
    int n = g_nav->w * g_nav->h * NAV_LAYERS;
    char path[128];
    if (g_surveyFor != g_nav->serial) {
        survey_free();
        int dn = 0;
        g_driveMask = nav_drive_mask(g_nav, &dn);
        g_nodeMat = calloc((size_t)n, 2); g_nodeObst = calloc((size_t)n, 1);
        g_surveyFor = g_nav->serial;
        if (!g_driveMask || !g_nodeMat || !g_nodeObst) { bot_log("survey: out of memory"); return; }
        bot_log("survey: %s - %d drivable node(s)", g_navName, dn);
        mat_cache_path(path, sizeof path);
        FILE *f = fopen(path, "rb"); int hdr[3];
        if (f) {
            int ok = fread(hdr, 4, 3, f) == 3 && hdr[0] == g_nav->w && hdr[1] == g_nav->h && hdr[2] == NAV_LAYERS &&
                     fread(g_nodeMat, 2, (size_t)n, f) == (size_t)n && fread(g_nodeObst, 1, (size_t)n, f) == (size_t)n;
            fclose(f);
            if (ok) { bot_log("survey: ground materials loaded from %s", path); survey_roads(); return; }
        }
        g_matCursor = 0;
        return;
    }
    if (g_matCursor < 0) return;
    int keepM = g_rayMask, keepF = g_rayFlags, rays = 0;
    double t0 = (double)GetTickCount();
    for (; g_matCursor < n && rays < 6000; g_matCursor++) {
        if (!g_driveMask[g_matCursor]) continue;
        float p[3], a[3], b[3], h[3], nr[3];
        nav_node_pos(g_nav, g_matCursor, p);
        a[0] = b[0] = p[0]; a[2] = b[2] = p[2]; a[1] = p[1] + 1.0f; b[1] = p[1] - 1.0f;
        rays += 5;
        g_rayMask = 8; g_rayFlags = 0x14;
        if (ray_hit(a, b, h, nr) > 0) g_nodeMat[g_matCursor] = mat_code();
        g_rayMask = 0xffff;   // (props: the engine's vault mask - HESCOs etc. are not in 8)
        static const float dir4[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
        for (int k = 0; k < 4 && !g_nodeObst[g_matCursor]; k++) {
            float s0[3] = {p[0], p[1] + 0.8f, p[2]}, s1[3] = {p[0] + dir4[k][0] * 1.4f, p[1] + 0.8f, p[2] + dir4[k][1] * 1.4f};
            if (ray_hit(s0, s1, h, nr) > 0 && nr[1] <= 0.65f) g_nodeObst[g_matCursor] = 1;   // (rising ground is no prop)
        }
        if ((double)GetTickCount() - t0 > 6) break;
    }
    g_rayMask = keepM; g_rayFlags = keepF;
    if (H->frame % 600 == 0) bot_log("survey: %s ground materials %d%%", g_navName, (int)(100.0 * g_matCursor / n));
    if (g_matCursor >= n) {
        g_matCursor = -1;
        int kinds = 0, no = 0; static unsigned char seen[65536 / 8]; memset(seen, 0, sizeof seen);
        for (int k = 0; k < n; k++) { no += g_nodeObst[k]; if (g_nodeMat[k] && !(seen[g_nodeMat[k] >> 3] & (1 << (g_nodeMat[k] & 7)))) { seen[g_nodeMat[k] >> 3] |= 1 << (g_nodeMat[k] & 7); kinds++; } }
        bot_log("survey: %s ground materials done - %d material(s), %d node(s) with a prop beside them", g_navName, kinds, no);
        mat_cache_path(path, sizeof path);
        FILE *f = fopen(path, "wb");
        if (f) { int hdr[3] = {g_nav->w, g_nav->h, NAV_LAYERS}; fwrite(hdr, 4, 3, f); fwrite(g_nodeMat, 2, (size_t)n, f); fwrite(g_nodeObst, 1, (size_t)n, f); fclose(f); }
        survey_roads();
    }
}
// "mapdump": the top layer of every cell for tools\navmap.py - header (w, h, x0, z0, cell, flags n) + per cell a byte:
// 0 nothing, 1 walkable, 2 water, 3 drivable, 4 road edge, 5 road middle, 6 prop beside; then the flags' x, z, owner.
static void cmd_mapdump(void)
{
    if (!g_nav) { bot_log("mapdump: no grid"); return; }
    char path[128]; snprintf(path, sizeof path, "BotMod_map_%s.bin", g_navName);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int w = g_nav->w, h = g_nav->h, fn = 0;
    float hd[3] = {g_nav->x0, g_nav->z0, g_nav->cell};
    for (int k = 0; k < g_flagN; k++) { float fp[3]; if (safe_read(g_flag[k] + 0x140, fp, 12) && (fp[0] || fp[2])) fn++; }
    fwrite(&w, 4, 1, f); fwrite(&h, 4, 1, f); fwrite(hd, 4, 3, f); fwrite(&fn, 4, 1, f);
    unsigned char *row = malloc((size_t)w);
    for (int z = 0; z < h; z++) {
        for (int x = 0; x < w; x++) {
            int c = (z * w + x) * NAV_LAYERS, v = 0;
            for (int l = 0; l < NAV_LAYERS && !v; l++) {
                int nd = c + l; unsigned char fl = g_nav->flags[nd];
                if (!(fl & (NAV_WALKABLE | NAV_WATER))) continue;
                v = (fl & NAV_WATER) ? 2 : 1;
                if (g_driveMask && g_driveMask[nd]) v = 3;
                if (g_roadMask && g_roadMask[nd] == 2) v = 4;
                if (g_roadMask && g_roadMask[nd] == 1) v = 5;
                if (g_nodeObst && g_nodeObst[nd] && v >= 3) v = 6;
            }
            row[x] = (unsigned char)v;
        }
        fwrite(row, 1, (size_t)w, f);
    }
    free(row);
    for (int k = 0; k < g_flagN; k++) { float fp[3]; int ow; if (safe_read(g_flag[k] + 0x140, fp, 12) && (fp[0] || fp[2])) { ow = (int)rd32(g_flag[k] + 0x118); fwrite(&fp[0], 4, 1, f); fwrite(&fp[2], 4, 1, f); fwrite(&ow, 4, 1, f); } }
    fclose(f);
    bot_log("mapdump: %s (%d x %d, %d flag(s))", path, w, h, fn);
}

// Per bot route over the grid: waypoints (x, y, z), the one being walked to, when it was planned and for which target.
#define BOT_PATH_MAX 96
static float g_path[MAX_BOTS][BOT_PATH_MAX * 3];
static int g_pathN[MAX_BOTS], g_pathK[MAX_BOTS];
static unsigned g_pathAt[MAX_BOTS];
static float g_pathFor[MAX_BOTS][2];
// ---- Route planning budget (BF3 plan_budget_left): at most 3 plans and 8 ms of planning in a tick, from a rolling credit -
// each tick earns PLAN_MS_AVG ms (up to 16 ms in reserve), a plan spends what it really took, so one slow A* is paid off over the
// next ticks. Refused: the bot keeps its route (or walks at the target) and asks again next tick. BF3 ticked 30 times a second
// with 8 ms a tick; BF4 ticks 60 times: 4 ms a tick is the same planning time a second. ----
#define PLAN_BUDGET_PER_TICK 3
#define PLAN_MS_PER_TICK 8.0
#define PLAN_MS_AVG 4.0
static unsigned g_planFrame, g_planCreditFrame, g_planBudgetHits; static int g_plansThisFrame;
static double g_planMsThisFrame, g_planCredit = 8.0;
static int plan_budget_left(void)
{
    if (g_planFrame != H->frame) { g_planFrame = H->frame; g_plansThisFrame = 0; g_planMsThisFrame = 0; }
    if (g_planCreditFrame != H->frame) {
        g_planCredit += PLAN_MS_AVG * (double)(H->frame - g_planCreditFrame > 30 ? 30 : H->frame - g_planCreditFrame);
        if (g_planCredit > 16.0) g_planCredit = 16.0;
        g_planCreditFrame = H->frame;
    }
    if (g_plansThisFrame < PLAN_BUDGET_PER_TICK && g_planMsThisFrame < PLAN_MS_PER_TICK && g_planCredit > 0) return 1;
    g_planBudgetHits++;
    return 0;
}
static void plan_spent(double ms) { g_plansThisFrame++; g_planMsThisFrame += ms; g_planCredit -= ms; }
// The point to steer at: the next waypoint of a route to (tx, ty, tz), planned when the grid is ready (else the target).
static void route_point(int i, const float *pos, float tx, float ty, float tz, float *ox, float *oz, int *last)
{
    *ox = tx; *oz = tz; *last = 1;
    if (!g_nav || g_navBuilding) { g_pathN[i] = 0; return; }
    float mdx = tx - g_pathFor[i][0], mdz = tz - g_pathFor[i][1];
    // replan every 2 s or when the target moved 5 m; after a FAILED plan only every 2 s (it used to retry every frame)
    if (H->frame - g_pathAt[i] > 120 || (g_pathN[i] && mdx * mdx + mdz * mdz > 25) || (!g_pathN[i] && !g_pathAt[i]) || g_pathAt[i] < g_replanAt) {
        // BF3 road mode: stuck twice in one spot within 30 s -> 60 s on the street cells (wide, open), if a route exists there
        if (!plan_budget_left()) goto follow;   // (the budget: next tick)
        int n = 0;
        float otx = tx, otz = tz;   // (the target asked for: replans compare against it)
        double _t0 = perf_now_ms();
        goal_fix(pos, &tx, &ty, &tz);
        if (H->frame < g_roadUntil[i] && g_streetMask) { nav_set_path_mask(g_streetMask); n = nav_find_path(g_nav, nav_ray, pos[0], pos[1], pos[2], tx, ty, tz, g_path[i], BOT_PATH_MAX); nav_set_path_mask(NULL); }
        if (!n) {   // (a goal on the bot's own area that the capped search does not reach - Titan's 580k cells: as far as it got, re-planned on the way)
            int same = g_twoLab && nav_node_label(g_nav, g_twoLab, pos[0], pos[1], pos[2]) == nav_node_label(g_nav, g_twoLab, tx, ty, tz);
            if (same) nav_set_partial(1);
            n = nav_find_path(g_nav, nav_ray, pos[0], pos[1], pos[2], tx, ty, tz, g_path[i], BOT_PATH_MAX);
            if (same) nav_set_partial(0);
        }
        if (!n) {   // no route: the stuck-spot blocks may have walled it in (Paracel carrier 11:24 - a defender fenced itself into 390 nodes
            static unsigned reopenAt; int back = H->frame - reopenAt > 10 * 60 ? nav_unblock_expired(g_nav, 1) : 0;   //  with its own blocks)
            if (back) { reopenAt = H->frame; bot_log("nav: bot %d has no route - %d stuck-spot block(s) reopened", i, back);
                        n = nav_find_path(g_nav, nav_ray, pos[0], pos[1], pos[2], tx, ty, tz, g_path[i], BOT_PATH_MAX); }
        }
        g_pathN[i] = n; g_pathK[i] = 0; g_pathAt[i] = H->frame; g_pathFor[i][0] = otx; g_pathFor[i][1] = otz;
        plan_spent(perf_now_ms() - _t0);
        if (perf_now_ms() - _t0 > 30) bot_log("slow: bot %d route %.0f ms (%d pts, %s)", i, perf_now_ms() - _t0, n, nav_last_error());
        static unsigned lastLog[MAX_BOTS];
        if (H->frame - lastLog[i] > 600 || !n) { lastLog[i] = H->frame; bot_log("nav: bot %d route %s (%d waypoint(s))%s%s", i, n ? "planned" : "FAILED", n,
                                                                                n ? "" : " - ", n ? "" : nav_last_error());
            if (!n && g_twoLab) bot_log("nav:   to %.0f %.0f %.0f (asked %.0f %.0f) - area %d -> %d", tx, ty, tz, otx, otz, nav_node_label(g_nav, g_twoLab, pos[0], pos[1], pos[2]), nav_node_label(g_nav, g_twoLab, tx, ty, tz)); }
    }
follow:
    if (!g_pathN[i]) return;
    while (g_pathK[i] < g_pathN[i] - 1) {
        float *w = g_path[i] + g_pathK[i] * 3, dx = w[0] - pos[0], dz = w[2] - pos[2];
        if (dx * dx + dz * dz > 2.25f) break;   // within 1.5 m: next waypoint
        g_pathK[i]++;
    }
    float *w = g_path[i] + g_pathK[i] * 3;
    *ox = w[0]; *oz = w[2]; *last = g_pathK[i] >= g_pathN[i] - 1;
}

// ---- Bot count (!bots / botcount): BotMod adds / removes engine-made bots to match, balanced, and keeps them spawned ----
#define BOTS_PAUSED (*(int *)(H->reserved + 488))   // "!bots off" (BF3 pause)
#define WANTED (*(int *)(H->reserved + 448))   // survives core reloads (not a server restart)
#define RVA_PSEUDO_REMOVE 0x0025d7f0          // PseudoPlayerManager::removePlayer(mgr, PseudoPlayer*)
typedef void (*PseudoRemove_t)(void *mgr, void *pp);
static void cmd_addp(const char *args);
static void cmd_spawnfull(const char *args);
// BF3's roster rules (roster_targets): the wanted count split so both teams reach the same size with the humans counted,
// HUMAN_SLOTS_PER_TEAM slots per team always left free for players; a human joining a team takes a bot off it.
#define HUMAN_SLOTS_PER_TEAM 2
#define DEFAULT_BOT_COUNT 8
static int team_capacity(void)   // players per team the server allows (live vars.maxPlayers via RCON, else the command line)
{
    int m = chat_max_players();
    if (m <= 0) { const char *p = strstr(GetCommandLineA(), "-Network.MaxClientCount "); m = p ? atoi(p + 24) : 0; }
    if (m <= 0) return 0;   // not known yet: add no bots
    {   // BF3: the game mode's own size when below the server's (BF4's stock sizes; the variant digit dropped: ConquestLarge0 ->
        // ConquestLarge), BotMod\\BotMod_modecaps.txt "<mode> <players>" lines override it
        static const struct { const char *n; int p; } kStock[] = {
            {"ConquestLarge", 64}, {"ConquestSmall", 32}, {"RushLarge", 32}, {"Obliteration", 32}, {"CaptureTheFlag", 32},
            {"Chainlink", 32}, {"CarrierAssaultLarge", 64}, {"CarrierAssaultSmall", 32}, {"AirSuperiority", 24},
            {"TeamDeathMatch", 20}, {"TeamDeathMatch0", 20}, {"Domination", 20}, {"Elimination", 10}, {"GunMaster", 20}, {"SquadObliteration", 10}};
        char md[64]; chat_game_mode(md, sizeof md);
        int ml = (int)strlen(md); while (ml > 0 && md[ml - 1] >= '0' && md[ml - 1] <= '9') md[--ml] = 0;
        int cap = 0;
        for (int k = 0; k < (int)(sizeof kStock / sizeof kStock[0]); k++) if (!_stricmp(kStock[k].n, md)) cap = kStock[k].p;
        char dir[MAX_PATH], path[MAX_PATH + 40], line[160], mn[64]; int v;
        GetModuleFileNameA(NULL, dir, sizeof dir); *strrchr(dir, '\\') = 0; char *up = strrchr(dir, '\\'); if (up) *up = 0;
        snprintf(path, sizeof path, "%s\\BotMod\\BotMod_modecaps.txt", dir);
        FILE *fl = fopen(path, "r");
        if (fl) { while (fgets(line, sizeof line, fl)) if (line[0] != '#' && sscanf(line, "%63s %d", mn, &v) == 2 && !_stricmp(mn, md) && v > 0) cap = v; fclose(fl); }
        static int logged = -1; if (cap != logged) { logged = cap; if (cap) bot_log("capacity: %s holds %d players, the server %d - the cap is %d", md, cap, m, cap < m ? cap : m); }
        if (cap && m > cap) m = cap;
    }
    if (m > MAX_BOTS + 2 * HUMAN_SLOTS_PER_TEAM) m = MAX_BOTS + 2 * HUMAN_SLOTS_PER_TEAM;
    return m / 2;
}
static void roster_targets(int *target, int *humans)
{
    humans[0] = humans[1] = humans[2] = 0; target[0] = target[1] = target[2] = 0;
    char *pl[128]; int n = all_players(pl, 128);
    for (int k = 0; k < n; k++) { int t = player_team(pl[k]); if (bot_index(pl[k]) < 0 && (t == 1 || t == 2)) humans[t]++; }
    int want = WANTED, cap = team_capacity(), room[3] = {0, 0, 0};
    for (int t = 1; t <= 2; t++) { room[t] = cap - humans[t] - HUMAN_SLOTS_PER_TEAM; if (room[t] < 0) room[t] = 0; }
    for (int T = cap; T >= 0; T--) {
        int b1 = T - humans[1], b2 = T - humans[2];
        if (b1 < 0) b1 = 0;
        if (b2 < 0) b2 = 0;
        if (b1 > room[1]) b1 = room[1];
        if (b2 > room[2]) b2 = room[2];
        if (b1 + b2 <= want) { target[1] = b1; target[2] = b2; break; }
    }
    if (target[1] + target[2] < want) {   // a spare bot (odd count) only where it makes the teams more even
        int s1 = humans[1] + target[1], s2 = humans[2] + target[2];
        if (s1 < s2 && target[1] < room[1]) target[1]++;
        else if (s2 < s1 && target[2] < room[2]) target[2]++;
    }
}
// BotMod\botcount_<game port>.txt if there is one (this instance's own count), else the shared BotMod\botcount.txt
static void bot_count_file(char *path, int n)
{
    char dir[MAX_PATH];
    GetModuleFileNameA(NULL, dir, sizeof dir);
    *strrchr(dir, '\\') = 0;
    char *up = strrchr(dir, '\\');
    if (up) *up = 0;
    snprintf(path, n, "%s\\BotMod\\botcount_%d.txt", dir, H->gamePort);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) snprintf(path, n, "%s\\BotMod\\botcount.txt", dir);
}
static void save_bot_count(void)
{
    char path[MAX_PATH + 64]; bot_count_file(path, sizeof path);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%d\n", WANTED); fclose(f); }
}
static void load_bot_count(void)
{
    if (WANTED) return;   // already set in this server run
    char path[MAX_PATH + 64]; bot_count_file(path, sizeof path);
    FILE *f = fopen(path, "r");
    int n = DEFAULT_BOT_COUNT;
    if (f) { if (fscanf(f, "%d", &n) != 1) n = DEFAULT_BOT_COUNT; fclose(f); }
    WANTED = n < 0 ? 0 : n > MAX_BOTS ? MAX_BOTS : n;
}
static void cmd_kill(const char *args);
static int bot_wait_revive(char *pl);
static char *g_removingPl; static unsigned g_removingAt;   // the bot being removed (killed, waiting out its death): not respawned meanwhile (15 s at most)
static void remove_bot(int i)   // through the engine (its manager frees the player)
{
    char *pp = bot_pp(i);
    if (!pp || rd64(pp) != (uint64_t)H->bots[i]) return;
    {   // never a living one, nor one waiting for a revive: killed first, removed once the engine has dealt with its death (server 2 crashed
        // 11:48 on a null virtual call in the spawn system the moment a living bot was removed for Obliteration's 32-player cap)
        static unsigned killedAt[MAX_BOTS]; char nm[40];
        if (g_removingPl != H->bots[i]) { g_removingPl = H->bots[i]; killedAt[i] = 0; }
        g_removingAt = H->frame;
        if (player_soldier(H->bots[i])) {
            if (H->frame - killedAt[i] > 5 * 60) { killedAt[i] = H->frame; char a[16]; snprintf(a, sizeof a, "%d", i); cmd_kill(a);
                bot_log("roster: %s is killed before it is removed", player_name(H->bots[i], nm, sizeof nm)); }
            return;
        }
        if (bot_wait_revive(H->bots[i]) || H->frame - killedAt[i] < 3 * 60) return;   // (its death / revive window first)
        g_removingPl = NULL;
    }
    int *sc = (int *)rd64(EXE(RVA_SET_SPAWNCOUNT));
    if (sc && *sc > 0) (*sc)--;
    char nm[40]; bot_log("roster: %s removed", player_name(H->bots[i], nm, sizeof nm));
    ((PseudoRemove_t)EXE(RVA_PSEUDO_REMOVE))(g_pseudoMgr, pp);
}
static int bot_wait_revive(char *pl);
// A squad mate a bot may spawn on (BF3): a bot of its squad, alive, on foot, on the ground (not swimming / falling), not in a
// fight, no enemy within SQUAD_SPAWN_CLEAR of it, and nobody spawned on it in the last 15 s.
#define SQUAD_SPAWN_CLEAR 25.0f
static unsigned g_mateSpawnAt[MAX_BOTS];
static int player_squad(char *pl);
static unsigned char g_gliding[MAX_BOTS];
static char *player_vehicle(char *pl);
static int squad_spawn_mate(int i)
{
    int team = player_team(H->bots[i]), sq = player_squad(H->bots[i]);
    if (sq < 1 || !g_nav || g_navBuilding) return -1;
    char *pl[128]; int n = all_players(pl, 128);
    for (int j = 0; j < H->botCount; j++) {
        char *so = player_soldier(H->bots[j]);
        float p[3], gp[3];
        if (j == i || !so || player_team(H->bots[j]) != team || player_squad(H->bots[j]) != sq || player_vehicle(H->bots[j])) continue;
        if (DRIVE(j)->enemy || g_gliding[j] || (g_mateSpawnAt[j] && H->frame - g_mateSpawnAt[j] < 15 * 60)) continue;
        if (!safe_read(so + OFF_SOLDIER_POS, p, 12) || !nav_snap(g_nav, p[0], p[1], p[2], gp) || fabsf(gp[1] - p[1]) > 1.5f) continue;
        int closeBy = 0;
        for (int k = 0; k < n && !closeBy; k++) {
            char *es = player_team(pl[k]) == 3 - team ? player_soldier(pl[k]) : NULL; float ep[3];
            if (es && safe_read(es + OFF_SOLDIER_POS, ep, 12) && (ep[0] - p[0]) * (ep[0] - p[0]) + (ep[2] - p[2]) * (ep[2] - p[2]) < SQUAD_SPAWN_CLEAR * SQUAD_SPAWN_CLEAR) closeBy = 1;
        }
        if (!closeBy) return j;
    }
    return -1;
}
static void botcount_tick(void)
{
    static unsigned last;
    if (H->frame - last < 20 || !g_pseudoMgr) return;   // three changes a second (BF3)
    last = H->frame;
    if (!team_capacity()) return;
    int target[3], humans[3], have[3] = {0, 0, 0};
    roster_targets(target, humans);
    char nm[40], want[40];
    for (int i = 0; i < H->botCount; i++) {
        int t, k = roster_ordinal(player_name(H->bots[i], nm, sizeof nm), &t);
        // not a roster bot (an old "BOT_nn"), or on the other team than its name says, or its name is not its slot's: out
        // (the roster adds the slot again under the right name)
        if (k < 0 || k >= 1000 || t != player_team(H->bots[i])) { bot_log("roster: %s is not a roster slot - removed", nm); remove_bot(i); return; }
        roster_name(t, k, want, sizeof want);
        if (strcmp(want, nm)) { bot_log("roster: %s is slot %d - now '%s', re-added", nm, k, want); remove_bot(i); return; }
        have[t]++;
    }
    // too many: the highest slot of the team furthest over (a tie: the team with more players)
    int t = 0, ex = 0;
    for (int q = 1; q <= 2; q++) { int e = have[q] - target[q]; if (e > ex || (e == ex && e > 0 && t && humans[q] + have[q] > humans[t] + have[t])) { ex = e; t = q; } }
    if (t) {
        int best = -1, bestOrd = -1;
        for (int i = 0; i < H->botCount; i++) {
            int bt, k = roster_ordinal(player_name(H->bots[i], nm, sizeof nm), &bt);
            if (bt == t && k > bestOrd) { bestOrd = k; best = i; }
        }
        if (best >= 0) { remove_bot(best); return; }
    }
    // the count is right but a slot past the team's size is held while one under it is empty: that bot out (refilled below)
    for (int q = 1; q <= 2; q++) {
        if (have[q] != target[q]) continue;
        int gap = 0, hi = -1, hiOrd = -1;
        for (int k = 0; k < target[q] && !gap; k++) { roster_name(q, k, want, sizeof want); if (!find_player_by_name(want)) gap = 1; }
        for (int i = 0; i < H->botCount; i++) { int bt, k = roster_ordinal(player_name(H->bots[i], nm, sizeof nm), &bt); if (bt == q && k > hiOrd) { hiOrd = k; hi = i; } }
        if (gap && hiOrd >= target[q]) { bot_log("roster: %s is past team %d's %d slots while one under it is empty - replaced", player_name(H->bots[hi], nm, sizeof nm), q, target[q]);
                                         remove_bot(hi); return; }
    }
    // too few: add one to the team with fewer bots (team 1 on a tie), its lowest empty slot
    t = 0;
    for (int q = 1; q <= 2; q++) if (have[q] < target[q] && (!t || have[q] < have[t])) t = q;
    if (t && H->botCount < MAX_BOTS) {
        for (int k = 0; k < MAX_BOTS; k++) {
            roster_name(t, k, want, sizeof want);
            if (find_player_by_name(want)) continue;
            char a[48]; snprintf(a, sizeof a, "%s %d", want, t);
            cmd_addp(a);
            return;
        }
    }
    if (BOTS_PAUSED) return;   // !bots off: nobody respawns
    if (!g_nav && g_navNothing && !g_navBuilding) {   // nothing to build the grid over (no flags / M-COMs, nobody alive - TDM, Obliteration: the
        // servers sat empty, 2026-11-05 11:43): one bot a side spawns, its spawn gives the grid an area (the 15 s retry builds it)
        int alive[3] = {0, 0, 0}; char *pls[128]; int np = all_players(pls, 128);
        for (int q = 0; q < np; q++) { int t = player_team(pls[q]); if ((t == 1 || t == 2) && player_soldier(pls[q])) alive[t]++; }
        for (int i = 0; i < H->botCount; i++) { int t = player_team(H->bots[i]);
            if ((t == 1 || t == 2) && !alive[t] && !player_soldier(H->bots[i])) { char a[24]; snprintf(a, sizeof a, "%d hq", i); cmd_spawnfull(a); alive[t]++;
                char nm[40]; bot_log("botcount: %s spawns first - no grid area known yet", player_name(H->bots[i], nm, sizeof nm)); return; } }
        return;
    }
    if (!g_nav || g_navBuilding) {   // (BF3: no spawning until the map's grid is complete - bots that cannot route only walk into walls)
        static unsigned said; if (H->frame - said > 30 * 60) { said = H->frame; bot_log("botcount: waiting for the nav grid before spawning"); }
        return;
    }
    for (int i = 0; i < H->botCount; i++)   // dead bots: respawn - on a squad mate if one is fit (BF3), else HQ - not while one may be revived
        if (!player_soldier(H->bots[i]) && !bot_wait_revive(H->bots[i]) && !(H->bots[i] == g_removingPl && H->frame - g_removingAt < 15 * 60)) {
            int m = squad_spawn_mate(i);
            char a[24];
            if (m >= 0) { snprintf(a, sizeof a, "%d @%d", i, m); g_mateSpawnAt[m] = H->frame; cmd_spawnfull(a); if (player_soldier(H->bots[i])) { char n1[40], n2[40]; bot_log("spawn: %s on squad mate %s", player_name(H->bots[i], n1, sizeof n1), player_name(H->bots[m], n2, sizeof n2)); return; } }
            snprintf(a, sizeof a, "%d hq", i); cmd_spawnfull(a); return;
        }
}

// ---- Vehicles: the engine's own "press E" path (ServerPlayer 0xbd9c70) ----
// Every 0.2 s it asks for the nearest enterable vehicle to the soldier (0xbcb8c0(soldier) -> the vehicle) and keeps it in
// player +0x14f8; on the interact input: seat = 0xbcb730(vehicle, player, -1 = any free one it may take), vehicle
// vt+0x230(vehicle, player, seat) = may enter, then 0xbcaf50(player, vehicle, seat) enters.
#define RVA_NEAREST_VEHICLE 0x00bcb8c0
#define RVA_PICK_SEAT       0x00bcb730
#define RVA_ENTER_VEHICLE   0x00bcaf50
#define VT_VEH_CAN_ENTER    0x230
typedef char *(*NearestVeh_t)(void *soldier);
typedef int (*PickSeat_t)(void *veh, void *pl, int seat);
typedef unsigned char (*CanEnter_t)(void *veh, void *pl, int seat);
typedef void (*EnterVeh_t)(void *pl, void *veh, int seat);
static char *player_ctrl(char *pl) { return (char *)rd64(pl + 0x14e8); }
static char *player_vehicle(char *pl)   // the vehicle a player is in (its controllable when that is not its soldier), NULL on foot
{
    char *c = player_ctrl(pl), *so = player_soldier(pl);
    return c && c != so ? c : NULL;
}
// ---- The vehicle list (BF3 vehicle_list): the engine's own spatial query that "press E" uses (0xbcb8c0): world =
// 0xc32f80(any soldier), query filter = 0x782a90(&q, vehicle type 0x142ff5f80, 0), 0x1d61a0(world, world + 0x9a470, &results,
// &q, &sphere xyz + radius) -> entries (minus 0x20) = the vehicles. A sphere over the whole map lists them all. ----
#define RVA_WORLD_OF        0x00c32f80
#define RVA_QUERY_FILTER    0x00782a90
#define RVA_SPHERE_QUERY    0x001d61a0
#define RVA_VEHICLE_TYPE    0x02ff5f80
#define RVA_FIXEDVEC_ALLOC  0x029253a0
static float g_vlRadius = 8000.0f; static int g_vlFrom = -1;
// ---- The vehicle registry (BF3 kept a vehicle list from a scan worker): a background thread reads the server's private
// read/write memory every VSCAN_PERIOD_MS for objects whose vtable is ServerVehicleEntity's (+0x1fe0b70) and posts the
// addresses; the game thread keeps the ones that still have that vtable and data (+0x30) with a name. Name = data +0x248
// (ID_P_VNAME_...), asset path = data +0x130 (Gameplay/Vehicles/...). (The engine's spatial query found only a few.) ----
#define VT_VEHICLE        0x01fe0b70
#define VSCAN_PERIOD_MS   20000
#define VREG_MAX          256
static char *volatile g_vscanOut[VREG_MAX]; static volatile LONG g_vscanN = -1;   // worker -> game thread (-1 = nothing new)
static char *g_vreg[VREG_MAX]; static int g_vregN;
static int vehicle_occupied(char *v);
static void vehicle_mark_used(char *v);
static int vehicle_pos(char *veh, float *p);
static char *g_vspdV[VREG_MAX]; static float g_vspdPos[VREG_MAX][3], g_vspd[VREG_MAX]; static int g_vspdN;   // speed (m/s) per vehicle, once a second
static HANDLE g_vscanThread; static volatile LONG g_vscanStop;
static DWORD WINAPI vscan_worker(LPVOID unused)
{
    (void)unused;
    uint64_t want = (uint64_t)(H->exeBase + VT_VEHICLE), want2 = (uint64_t)(H->exeBase + VT_LADDER_COMP), want3 = (uint64_t)(H->exeBase + VT_SUPPLY_SPHERE);
    uint64_t want4 = (uint64_t)(H->exeBase + VT_INTERACTION), want5 = (uint64_t)(H->exeBase + VT_STATIC_MODEL), want6 = (uint64_t)(H->exeBase + VT_TRACK_PLAYER), want7 = (uint64_t)(H->exeBase + VT_SERVER_WEAPON);
    static uint64_t buf[1 << 17];   // 1 MB
    while (!g_vscanStop) {
        char *found[VREG_MAX], *lad[MAX_LADDERS], *pk[MAX_PACKS], *ia[MAX_RUSH_OBJ], *cr[MAX_RUSH_OBJ], *tk[MAX_TRACK], *bm[MAX_BOMB_MODELS]; static char *vw[MAX_VWEAPONS]; int n = 0, nl = 0, np = 0, ni = 0, nc = 0, nt = 0, nb = 0, nw = 0;
        MEMORY_BASIC_INFORMATION mi;
        for (char *a = (char *)0x10000; !g_vscanStop && VirtualQuery(a, &mi, sizeof mi) == sizeof mi; a = (char *)mi.BaseAddress + mi.RegionSize) {
            if (mi.State != MEM_COMMIT || mi.Type != MEM_PRIVATE || !(mi.Protect & (PAGE_READWRITE)) || (mi.Protect & PAGE_GUARD)) continue;
            if ((uint64_t)mi.BaseAddress > 0x7ff000000000ull) break;
            for (size_t off = 0; off < mi.RegionSize && n < VREG_MAX; off += sizeof buf) {
                size_t len = mi.RegionSize - off < sizeof buf ? mi.RegionSize - off : sizeof buf;
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), (char *)mi.BaseAddress + off, buf, len, &got)) continue;
                for (size_t q = 0; q < got / 8 && n < VREG_MAX; q += 2) {   // (16-aligned objects)
                    if (buf[q] == want) found[n++] = (char *)mi.BaseAddress + off + q * 8;
                    else if (buf[q] == want2 && nl < MAX_LADDERS) lad[nl++] = (char *)mi.BaseAddress + off + q * 8;
                    else if (buf[q] == want3 && np < MAX_PACKS) pk[np++] = (char *)mi.BaseAddress + off + q * 8;
                    else if (buf[q] == want4 && ni < MAX_RUSH_OBJ) ia[ni++] = (char *)mi.BaseAddress + off + q * 8;
                    else if (buf[q] == want6 && nt < MAX_TRACK) tk[nt++] = (char *)mi.BaseAddress + off + q * 8;
                    else if (buf[q] == want7 && nw < MAX_VWEAPONS) vw[nw++] = (char *)mi.BaseAddress + off + q * 8;
                    else if (buf[q] == want5 && nc < MAX_RUSH_OBJ) {   // (a static model: only the M-COM crates)
                        char *o = (char *)mi.BaseAddress + off + q * 8, nm[96] = ""; uint64_t d = rd64(o + 0x30), m = d ? rd64((void *)(d + 0x98)) : 0, sp = m ? rd64((void *)(m + 0x10)) : 0;
                        if (sp && safe_read((void *)sp, nm, 95)) { nm[95] = 0; if (strstr(nm, "cratemilitary_01_obl")) cr[nc++] = o;
                                                                   else if (strstr(nm, "obliterationbomb_01") && nb < MAX_BOMB_MODELS) bm[nb++] = o; }
                    }
                }
            }
        }
        for (int k = 0; k < n; k++) g_vscanOut[k] = found[k];
        InterlockedExchange(&g_vscanN, n);
        for (int k = 0; k < ni; k++) g_intScan[k] = ia[k];
        InterlockedExchange(&g_intScanN, ni);
        for (int k = 0; k < nc; k++) g_crateScan[k] = cr[k];
        InterlockedExchange(&g_crateScanN, nc);
        for (int k = 0; k < nt; k++) g_trackScan[k] = tk[k];
        InterlockedExchange(&g_trackScanN, nt);
        for (int k = 0; k < nb; k++) g_bombModelScan[k] = bm[k];
        InterlockedExchange(&g_bombModelScanN, nb);
        for (int k = 0; k < nw; k++) g_vwScan[k] = vw[k];
        InterlockedExchange(&g_vwScanN, nw);
        for (int k = 0; k < np; k++) g_packScan[k] = pk[k];
        InterlockedExchange(&g_packScanN, np);
        if (InterlockedCompareExchange(&g_ladScanN, -2, -2) != -2) { for (int k = 0; k < nl; k++) g_ladScan[k] = lad[k]; InterlockedExchange(&g_ladScanN, nl); }
        for (int t = 0; t < VSCAN_PERIOD_MS / 100 && !g_vscanStop; t++) Sleep(100);
    }
    return 0;
}
static int vehicle_valid(char *v)
{
    char *d;
    char nm[12] = "";
    return v && rd64(v) == (uint64_t)EXE(VT_VEHICLE) && (d = (char *)rd64(v + 0x30)) && rd64(d + 0x248) > 0x10000 &&
           safe_read((void *)rd64(d + 0x248), nm, 11) && !memcmp(nm, "ID_P_VNAME_", 11);   // (pooled / dead objects fail this)
}
static const char *vehicle_name(char *v, char *out, int n)   // "Z11" from ID_P_VNAME_Z11
{
    char *d = (char *)rd64(v + 0x30), str[64] = "";
    uint64_t sp = d ? rd64(d + 0x248) : 0;
    if (sp && safe_read((void *)sp, str, 63)) { str[63] = 0; snprintf(out, n, "%s", !strncmp(str, "ID_P_VNAME_", 11) ? str + 11 : str); }
    else snprintf(out, n, "?");
    return out;
}
static void vreg_tick(void)
{
    if (!g_vscanThread) { g_vscanStop = 0; g_vscanThread = CreateThread(NULL, 0, vscan_worker, NULL, 0, NULL); }
    LONG n = InterlockedExchange(&g_vscanN, -1);
    if (n >= 0) {
        int c = 0;
        for (int k = 0; k < n; k++) if (vehicle_valid(g_vscanOut[k])) g_vreg[c++] = g_vscanOut[k];
        if (c != g_vregN) bot_log("vehicles: %d on the map", c);
        g_vregN = c;
    }
    for (int k = 0; k < g_vregN; k++) if (!vehicle_valid(g_vreg[k])) { g_vreg[k] = g_vreg[--g_vregN]; k--; }   // gone since the scan
    if (H->frame % 60 == 30) for (int k = 0; k < g_vregN; k++) if (vehicle_occupied(g_vreg[k])) vehicle_mark_used(g_vreg[k]);
    if (H->frame % 60 == 0) {   // speeds
        static char *nv[VREG_MAX]; static float np[VREG_MAX][3], ns[VREG_MAX];
        for (int k = 0; k < g_vregN; k++) {
            float p[3] = {0}; vehicle_pos(g_vreg[k], p); nv[k] = g_vreg[k]; memcpy(np[k], p, 12); ns[k] = 0;
            for (int q = 0; q < g_vspdN; q++) if (g_vspdV[q] == g_vreg[k]) { ns[k] = sqrtf((p[0] - g_vspdPos[q][0]) * (p[0] - g_vspdPos[q][0]) + (p[2] - g_vspdPos[q][2]) * (p[2] - g_vspdPos[q][2])); break; }
        }
        for (int k = 0; k < g_vregN; k++) { g_vspdV[k] = nv[k]; memcpy(g_vspdPos[k], np[k], 12); g_vspd[k] = ns[k]; }
        g_vspdN = g_vregN;
    }
}
// Vehicle health (read like its health getter: [veh+0x1f0] vt+0xe8 = 0xbfe920 -> 0xb56140): h = [[veh+0x1f0] +0x70]; parts
// [h+0x28 .. h+0x30), 24 bytes each: [+0] -> max health (float), [+8] current; health = the lowest current / max of the
// parts. Returns the fraction 0..1 (1 with no parts / not readable), -1 if not a vehicle.
static float vehicle_health_frac(char *v)
{
    char *comp = v ? (char *)rd64(v + 0x1f0) : NULL, *h = comp ? (char *)rd64(comp + 0x70) : NULL;
    if (!comp) return -1;
    if (!h) return 1.0f;
    char *b = (char *)rd64(h + 0x28), *e = (char *)rd64(h + 0x30);
    if (!b || e <= b || (e - b) / 24 > 64) return 1.0f;
    float frac = 1e30f; int any = 0;
    for (char *q = b; q < e; q += 24) {
        float mx = 0, cur = 0; char *mp = (char *)rd64(q);
        if (!mp || !safe_read(mp, &mx, 4) || !safe_read(q + 8, &cur, 4) || mx == 0) continue;
        if (cur / mx < frac) frac = cur / mx;
        any = 1;
    }
    return any ? (frac < 0 ? 0 : frac) : 1.0f;
}
static float vehicle_speed(char *v) { for (int k = 0; k < g_vspdN; k++) if (g_vspdV[k] == v) return g_vspd[k]; return 0; }
static int vehicle_occupied(char *v);
static void vscan_stop(void) { if (g_vscanThread) { g_vscanStop = 1; WaitForSingleObject(g_vscanThread, 5000); CloseHandle(g_vscanThread); g_vscanThread = NULL; } }

static int vehicle_list(char **out, int max)
{
    char *pl[128], *so = NULL; int n = all_players(pl, 128);
    if (g_vlFrom >= 0 && g_vlFrom < H->botCount) so = player_soldier(H->bots[g_vlFrom]);
    for (int k = 0; k < n && !so; k++) so = player_soldier(pl[k]);
    if (!so) return 0;
    char *world = ((char *(*)(void *))EXE(RVA_WORLD_OF))(so);
    if (!world) return 0;
    static uint64_t vec[5 + 0x2000 / 8];   // fixed_vector: begin, end, capacity end, allocator, inline buffer pointer, buffer
    char *buf = (char *)&vec[5];
    vec[0] = vec[1] = vec[4] = (uint64_t)buf; vec[2] = (uint64_t)(buf + 0x2000); vec[3] = (uint64_t)EXE(RVA_FIXEDVEC_ALLOC);
    uint64_t q[8] = {0};
    ((void (*)(void *, void *, int))EXE(RVA_QUERY_FILTER))(q, EXE(RVA_VEHICLE_TYPE), 0);
    float sphere[4] __attribute__((aligned(16))) = {0, 0, 0, g_vlRadius};
    { float p[3]; if (safe_read(so + OFF_SOLDIER_POS, p, 12)) { sphere[0] = p[0]; sphere[1] = p[1]; sphere[2] = p[2]; } }
    ((void (*)(void *, void *, void *, void *, void *))EXE(RVA_SPHERE_QUERY))(world, world + 0x9a470, vec, q, sphere);
    int c = 0;
    for (uint64_t *e = (uint64_t *)vec[0]; e < (uint64_t *)vec[1] && c < max; e++) if (*e) out[c++] = (char *)(*e - 0x20);
    return c;
}

// Put a bot in vehicle `veh` (any free seat the engine gives it); 1 if it is in.
// ---- Boarding safety (BF3, its recurring engine crash): a player who left a vehicle by dying (its soldier gone / dead with
// the vehicle gone from it) holds that vehicle BOARD_SETTLE frames - the engine is often freeing it right then; every bot
// boarding checks it. ----
#define BOARD_SETTLE (3 * 60)
static struct { char *veh; unsigned until; } g_boardHold[16];
static int vehicle_board_safe(char *veh)
{
    for (int k = 0; k < 16; k++) if (g_boardHold[k].veh == veh && H->frame < g_boardHold[k].until) return 0;
    return 1;
}
static void occupant_death_tick(void)
{
    static char *prevPl[128], *prevVeh[128];
    char *pl[128]; int n = all_players(pl, 128);
    for (int k = 0; k < 128; k++) {
        char *p = k < n ? pl[k] : NULL, *veh = p ? player_vehicle(p) : NULL;
        if (p && p == prevPl[k] && prevVeh[k] && veh != prevVeh[k] && !player_soldier(p)) {
            int slot = 0;
            for (int q = 0; q < 16; q++) if (g_boardHold[q].veh == prevVeh[k] || H->frame >= g_boardHold[q].until) { slot = q; break; }
            g_boardHold[slot].veh = prevVeh[k]; g_boardHold[slot].until = H->frame + BOARD_SETTLE;
            char nm[40]; bot_log("vehicle: %s died in the %p - nobody boards it for %d s", player_name(p, nm, sizeof nm), prevVeh[k], BOARD_SETTLE / 60);
        }
        prevPl[k] = p; prevVeh[k] = veh;
    }
}
static int is_pilot_bot(int i);
static int bot_board(int i, char *veh)
{
    {   // BF3: under 30% Pilots only, nobody under 15% (boarding a burning one crashed BF3)
        float hf = vehicle_health_frac(veh); char nm[40];
        if (hf >= 0 && (hf < 0.15f || (hf < 0.30f && !is_pilot_bot(i)))) { bot_log("vehicle: %s stays out - it is at %.0f%%", player_name(H->bots[i], nm, sizeof nm), hf * 100.0f); return 0; }
    }
    if (!vehicle_board_safe(veh)) { char nm[40]; bot_log("vehicle: %s waits - someone just died in the %p", player_name(H->bots[i], nm, sizeof nm), veh); return 0; }
    char *pl = H->bots[i], nm[40];
    int seat = ((PickSeat_t)EXE(RVA_PICK_SEAT))(veh, pl, -1);
    if (seat < 0) { bot_log("vehicle: %s finds no free seat", player_name(pl, nm, sizeof nm)); return 0; }
    if (!((CanEnter_t)rd64((void *)(rd64(veh) + VT_VEH_CAN_ENTER)))(veh, pl, seat)) { bot_log("vehicle: %s may not enter seat %d", player_name(pl, nm, sizeof nm), seat); return 0; }
    ((EnterVeh_t)EXE(RVA_ENTER_VEHICLE))(pl, veh, seat);
    bot_log("vehicle: %s enters seat %d (now in %p)", player_name(pl, nm, sizeof nm), seat, player_vehicle(pl));
    return player_vehicle(pl) == veh;
}

// ---- "Get in" / "Get out" (BF3's order_reaction): a human in a vehicle calls Get in -> as many of the nearest team mate
// bots within GETIN_RADIUS as there are free seats walk over (following the caller) and board within GETIN_REACH of it;
// one that has not boarded in GETIN_BOARD_FRAMES (or finds it full) goes back to its own business. Pilots never answer
// (they drive their own). Get out: the bots in the caller's vehicle get out. A bot in a vehicle with no human aboard
// for 3 s gets out (BF3 stranded_in_vehicle_tick). Getting out = the interact input held 0.3 s, like a player's E. ----
static int g_giveOn[MAX_BOTS];   // (a give job running - defined with the orders below)
#define GETIN_RADIUS 30.0f
#define GETIN_REACH  7.0f
#define GETIN_BOARD_FRAMES (12 * 60)
#define IN_INTERACT  0x5bdca916
static unsigned g_boardUntil[MAX_BOTS], g_exitUntil[MAX_BOTS], g_strandedSince[MAX_BOTS];
static int g_vehHold;   // "vehhold 1": bots stay in vehicles with no human aboard (tests)
static char *g_boardVeh[MAX_BOTS];
static int is_pilot_bot(int i);
static unsigned char g_sRider[MAX_BOTS];
static int roster_is_pilot_name(char *pl) { char nm[40]; return strstr(player_name(pl, nm, sizeof nm), "Pilot") != NULL; }
static float bot_dist_to(int i, char *pl)
{
    char *a = player_soldier(H->bots[i]), *b = player_soldier(pl);
    float p[3], q[3];
    if (!a || !b || !safe_read(a + OFF_SOLDIER_POS, p, 12) || !safe_read(b + OFF_SOLDIER_POS, q, 12)) return 1e30f;
    return sqrtf((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]));
}
static int vehicle_free_seats(char *veh, char *asker)
{
    int n = 0;
    for (int k = 0; k < 16; k++) if (((CanEnter_t)rd64((void *)(rd64(veh) + VT_VEH_CAN_ENTER)))(veh, asker, k)) n++;
    return n;
}
static void bot_exit_vehicle(int i) { g_exitUntil[i] = H->frame + 18; }
static void order_get_in(char *sender)
{
    char *sveh = player_vehicle(sender), nm[40], bn[40];
    player_name(sender, nm, sizeof nm);
    if (!sveh) return;
    int team = player_team(sender), seats = -1;
    for (int n = 0; seats < 0 || n < seats; n++) {   // only as many bots as there are free seats, nearest first
        int i = -1;
        float bestD = GETIN_RADIUS;
        for (int j = 0; j < H->botCount; j++) {
            if (player_team(H->bots[j]) != team || player_vehicle(H->bots[j]) || !player_soldier(H->bots[j])) continue;
            if (g_boardUntil[j] && g_boardVeh[j] == sveh) continue;   // already coming
            if (roster_is_pilot_name(H->bots[j])) continue;          // a Pilot never answers "Get in": it drives its own
            float d = bot_dist_to(j, sender);
            if (d < bestD) { bestD = d; i = j; }
        }
        if (i < 0) {
            if (n == 0) for (int j = 0, shown = 0; j < H->botCount && shown < 4; j++) {   // nobody answered: why, for the nearest few
                if (player_team(H->bots[j]) != team || !player_soldier(H->bots[j])) continue;
                float d = bot_dist_to(j, sender);
                if (d > 40.0f) continue;
                shown++;
                bot_log("getin: %s %.0f m from %s - %s", player_name(H->bots[j], bn, sizeof bn), d, nm, player_vehicle(H->bots[j]) ? "in a vehicle" :
                        roster_is_pilot_name(H->bots[j]) ? "a Pilot (drives its own)" : d >= GETIN_RADIUS ? "too far (30 m)" : "already coming");
            }
            break;
        }
        if (seats < 0) { seats = vehicle_free_seats(sveh, H->bots[i]); if (!seats) { bot_log("getin: %s's vehicle is full", nm); break; } }
        BotDrive *d = DRIVE(i);
        d->enemy = NULL; d->aimOn = 0; d->nact = 0; g_giveOn[i] = 0;   // a human's call is an interrupt
        d->on = 1; d->mode = 2; d->manual = 1; snprintf(d->follow, sizeof d->follow, "%s", nm);   // riding along = following the driver
        g_boardUntil[i] = H->frame + GETIN_BOARD_FRAMES; g_boardVeh[i] = sveh;
        bot_log("brain: %s gets in %s's vehicle", player_name(H->bots[i], bn, sizeof bn), nm);
    }
}
static void order_get_out(char *sender)
{
    char *sveh = player_vehicle(sender), bn[40];
    if (!sveh) return;
    for (int i = 0; i < H->botCount; i++)
        if (H->bots[i] != sender && player_vehicle(H->bots[i]) == sveh) { bot_exit_vehicle(i); bot_log("vehicle: %s gets out (Get out)", player_name(H->bots[i], bn, sizeof bn)); }
}
static void vehicle_tick(void)
{
    char bn[40];
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *veh = player_vehicle(H->bots[i]);
        if (g_exitUntil[i]) {   // getting out: the interact input held
            if (H->frame < g_exitUntil[i] && veh) { g_inject[i].hash[0] = IN_INTERACT; g_inject[i].val[0] = 1; g_inject[i].n = 1; }
            else { g_exitUntil[i] = 0; if (g_inject[i].n && g_inject[i].hash[0] == IN_INTERACT) g_inject[i].n = 0; }
            continue;
        }
        if (g_boardUntil[i]) {   // walking to a vehicle to board it
            char *cp = find_player_by_name(d->follow);
            if (veh || !cp || player_vehicle(cp) != g_boardVeh[i] || H->frame > g_boardUntil[i] || !player_soldier(H->bots[i])) {
                if (!veh) bot_log("getin: %s gives up boarding (%s)", player_name(H->bots[i], bn, sizeof bn), !cp || player_vehicle(cp) != g_boardVeh[i] ? "the driver left it" : "12 s");
                g_boardUntil[i] = 0; d->mode = 0; d->manual = 0; d->fwd = d->turn = d->strafe = 0;
                continue;
            }
            if (bot_dist_to(i, cp) < GETIN_REACH) {
                if (!vehicle_free_seats(g_boardVeh[i], H->bots[i])) { bot_log("getin: %s finds it full", player_name(H->bots[i], bn, sizeof bn)); g_boardUntil[i] = 0; d->mode = 0; d->manual = 0; continue; }
                d->mode = 0; d->fwd = d->turn = d->strafe = 0;
                if (bot_board(i, g_boardVeh[i])) { g_boardUntil[i] = 0; d->manual = 0; }
            }
            continue;
        }
        if (!veh) { g_strandedSince[i] = 0; continue; }
        // riding: a human aboard is the point; nobody human for 3 s -> out
        int human = 0;
        char *pl[128]; int n = all_players(pl, 128);
        for (int k = 0; k < n && !human; k++) if (bot_index(pl[k]) < 0 && player_vehicle(pl[k]) == veh) human = 1;
        for (int b = 0; b < H->botCount && !human; b++) if (b != i && player_vehicle(H->bots[b]) == veh && is_pilot_bot(b) && rd32(H->bots[b] + 0x14e0) == 0) human = 1;   // (a Pilot drives it: a taxi / ride)
        if (human || g_vehHold || is_pilot_bot(i) || g_sRider[i]) { g_strandedSince[i] = 0; continue; }   // (a Pilot drives its own - pilot_tick)
        if (!g_strandedSince[i]) { g_strandedSince[i] = H->frame ? H->frame : 1; continue; }
        if (H->frame - g_strandedSince[i] < 3 * 60) continue;
        g_strandedSince[i] = 0;
        bot_log("vehicle: %s is in a vehicle nobody drives for it - gets out", player_name(H->bots[i], bn, sizeof bn));
        bot_exit_vehicle(i);
    }
}

// ---- Bots ask for help themselves (BF3 self_requests): checked once a second, not in a vehicle, 30 s apart per kind -
// "Need ammo" when the primary has no spare magazines left (reserve 0; BF3: spare 0 with spares to begin with), "Need medic"
// under SELF_HEAL_BELOW health. Other bots answer as they do for a player's call (the nearest carrier brings the bag).
// Health = [soldier +0x1f0] +0x20 (max +0x24) - VERIFIED 2026-11-04: the user's grenade took his 100 down (read 87.5 after
// regen). (BF3 also called "Need ammo" when out of rockets - BF4 bots do not fire rockets yet. BF3 said it on the radio:
// the BF4 radio call is not found yet, so only the reaction happens.)
#define SELF_REQUEST_COOLDOWN (30 * 60)
#define SELF_HEAL_BELOW       50.0f
static float soldier_health(char *so) { char *h = so ? (char *)rd64(so + 0x1f0) : NULL; float v; return h && safe_read(h + 0x20, &v, 4) ? v : -1; }
static int player_ammo(char *pl, int *mag, int *reserve);
static unsigned char g_primaryDry[MAX_BOTS];   // the primary ran out of reserve (set by the fight when it went to the pistol)
static void self_requests_tick(void)
{
    static unsigned ammoAt[MAX_BOTS], healAt[MAX_BOTS];
    for (int i = 0; i < H->botCount; i++) {
        if ((H->frame + i) % 60) continue;
        char *pl = H->bots[i], *so = player_soldier(pl), nm[40];
        if (!so) { g_primaryDry[i] = 0; continue; }   // (a new life: full ammo)
        if (player_vehicle(pl)) continue;
        int mag, res;
        int dry = g_primaryDry[i] || (!DRIVE(i)->pistol && player_ammo(pl, &mag, &res) && res == 0);
        if (dry && H->frame - ammoAt[i] > SELF_REQUEST_COOLDOWN && g_ordN < 8) {
            ammoAt[i] = H->frame;
            bot_log("brain: %s has no spare magazines - Need ammo", player_name(pl, nm, sizeof nm));
            g_ord[g_ordN].from = pl; g_ord[g_ordN].to = NULL; g_ord[g_ordN].type = ORD_NEED_AMMO; g_ordN++;
        }
        float h = soldier_health(so);
        if (h > 0 && h < SELF_HEAL_BELOW && H->frame - healAt[i] > SELF_REQUEST_COOLDOWN && g_ordN < 8) {
            healAt[i] = H->frame;
            bot_log("brain: %s is hurt (%.0f hp) - Need medic", player_name(pl, nm, sizeof nm), h);
            g_ord[g_ordN].from = pl; g_ord[g_ordN].to = NULL; g_ord[g_ordN].type = ORD_NEED_MEDIC; g_ordN++;
        }
    }
}

// ---- Reactions to commo-rose orders a player gives a bot ----
// need ammo / need medic: face the sender, gadget 1 (ammo or med bag by kit), throw it, primary again.
// go go go: follow the sender (routed). negative: stop following.
static void ride_request(char *caller);
static void repair_call_by(char *caller, char *veh);
typedef struct GiveJob { int bot; char who[24]; unsigned at; int act; int walking; } GiveJob;
static GiveJob g_give[MAX_BOTS]; static int g_giveOn[MAX_BOTS];
static void orders_tick(void)
{
    for (int k = 0; k < g_ordN; k++) {
        if (bot_index(g_ord[k].from) < 0 && g_ord[k].type == ORD_GET_IN) { order_get_in(g_ord[k].from); continue; }
        if (g_ord[k].type == ORD_NEED_RIDE) { ride_request(g_ord[k].from); continue; }
        if (g_ord[k].type == ORD_NEED_REPAIR && player_vehicle(g_ord[k].from)) { repair_call_by(g_ord[k].from, player_vehicle(g_ord[k].from)); continue; }   // (BF3: engineers come)
        if (bot_index(g_ord[k].from) < 0 && g_ord[k].type == ORD_GET_OUT) { order_get_out(g_ord[k].from); continue; }
        int b = bot_index(g_ord[k].to);
        int untargeted = !g_ord[k].to && (g_ord[k].type == ORD_NEED_AMMO || g_ord[k].type == ORD_NEED_MEDIC);
        if (b < 0 && !untargeted) continue;
        char nm[40]; player_name(g_ord[k].from, nm, sizeof nm);
        BotDrive *d = b >= 0 ? DRIVE(b) : NULL;
        switch (g_ord[k].type) {
        case ORD_NEED_AMMO: case ORD_NEED_MEDIC: {
            const char *item = g_ord[k].type == ORD_NEED_AMMO ? "ammo" : "medic";
            int g = -1, act = b >= 0 && player_soldier(H->bots[b]) ? kit_gadget_action(H->bots[b], item) : 0;
            if (act) g = b;
            else {   // the asked bot has none: the nearest team mate bot that carries one (within 60 m)
                char *fs = player_soldier(g_ord[k].from);
                float fp[3], bd = 60 * 60;
                if (fs && safe_read(fs + OFF_SOLDIER_POS, fp, 12))
                    for (int q = 0; q < H->botCount; q++) {
                        char *qs = player_soldier(H->bots[q]);
                        float qp[3];
                        int qa;
                        if (!qs || H->bots[q] == g_ord[k].from || player_team(H->bots[q]) != player_team(g_ord[k].from) || !safe_read(qs + OFF_SOLDIER_POS, qp, 12)) continue;
                        if (!(qa = kit_gadget_action(H->bots[q], item))) continue;
                        float dd = (qp[0] - fp[0]) * (qp[0] - fp[0]) + (qp[2] - fp[2]) * (qp[2] - fp[2]);
                        if (dd < bd) { bd = dd; g = q; act = qa; }
                    }
            }
            if (g < 0) { bot_log("order: %s asked for %s - no bot nearby carries any", nm, item); break; }
            g_giveOn[g] = 1; g_give[g].bot = g; g_give[g].act = act; g_give[g].walking = 1; g_give[g].at = H->frame;
            snprintf(g_give[g].who, sizeof g_give[g].who, "%s", nm);
            BotDrive *gd = DRIVE(g);
            gd->on = 1; gd->mode = 2; snprintf(gd->follow, sizeof gd->follow, "%s", nm);   // come over first
            bot_log("order: bot %d (%s) brings %s %s (gadget action %d)", g, kClassName[BOT_CLASS(g) & 3], nm, item, act);
            break; }
        case ORD_GO_GO_GO:
            d->on = 1; d->mode = 2; snprintf(d->follow, sizeof d->follow, "%s", nm);
            bot_log("order: bot %d follows %s", b, nm);
            break;
        case ORD_NEGATIVE:
            if (d->mode == 2) { d->mode = 0; d->fwd = d->turn = d->strafe = 0; bot_log("order: bot %d stops following", b); }
            break;
        }
    }
    g_ordN = 0;
    for (int b = 0; b < H->botCount; b++) {   // the bag throw: aim 0.6 s, gadget 1 (held 0.5 s - 4 frames did nothing), 1.5 s to draw it, fire, primary
        if (!g_giveOn[b]) continue;
        BotDrive *d = DRIVE(b);
        if (g_give[b].walking) {   // walking over (follow mode stops it ~3 m away), up to 30 s
            char *me = player_soldier(H->bots[b]), *tp = find_player_by_name(g_give[b].who), *ts = tp ? player_soldier(tp) : NULL;
            float a[3], c[3];
            if (!me || !ts || H->frame - g_give[b].at > 1800) { g_giveOn[b] = 0; d->mode = 0; continue; }
            safe_read(me + OFF_SOLDIER_POS, a, 12); safe_read(ts + OFF_SOLDIER_POS, c, 12);
            if ((a[0] - c[0]) * (a[0] - c[0]) + (a[2] - c[2]) * (a[2] - c[2]) > 4.5f * 4.5f) continue;
            g_give[b].walking = 0; g_give[b].at = H->frame; d->mode = 0; d->fwd = d->turn = 0;
        }
        unsigned t = H->frame - g_give[b].at;
        if (t == 0) { d->on = 1; d->aimOn = 1; snprintf(d->aimAt, sizeof d->aimAt, "%s", g_give[b].who); if (d->mode) d->fwd = 0; }
        // Inputs found with the user 2026-11-04: 33ebbc11 = QUICK-DROP of kit slot entry 2's item (medic / ammo bag) - the weapon
        // in hand stays out; 33ebbc16 = select it and throw (leaves it in hand); 33ebbc10 = secondary (pistol). The pseudo
        // gadget actions 13 / 14 select nothing on these bots.
        if (t == 36) { d->aimPitch = -0.6f; d->aimAt[0] = 0; }   // look down at the feet
        if (t == 60) { g_inject[b].hash[0] = g_give[b].act == 14 ? IN_THROW_GADGET2 : IN_QUICK_GADGET1; g_inject[b].val[0] = 1; g_inject[b].n = 1; }
        if (t == 100 && g_give[b].act == 14) { g_inject[b].hash[0] = IN_PRIMARY; g_inject[b].val[0] = 1; g_inject[b].n = 1; }   // (thrown from the hand: rifle back)
        if (t == 118 && g_give[b].act == 14) g_inject[b].n = 0;
        if (t == 90) g_inject[b].n = 0;
        if (t == 120) { d->aimOn = 0; d->turn = 0; g_giveOn[b] = 0; }
    }
}

// ---- Medics revive (BF3 revive_scan / revive_tick): a team mate whose soldier went away (killed, not in a vehicle) is
// "down" at its last position for DOWNED_WINDOW_FRAMES; a free Medic bot with a defib within REVIVE_RANGE runs there,
// stands REVIVE_REACH from the body, defib out (33ebbc17 = the user's key 3, read with inwatch 2026-11-04; 33ebbc14 = knife), looks at the body,
// holds the trigger 1 s (charge) and lets go (shock), again until the body gets up or the window ends. Back up within 10 m
// of the body = revived; elsewhere = redeployed. ----
#define DOWNED_WINDOW_FRAMES (10 * 60)
#define VT_SOLDIER_OBJ 0x02105df0   // ServerSoldierEntity vtable
static int g_reviveCall = 0;   // the engine revive call on a shock (off - see revive_tick)
#define REVIVE_RANGE 35.0f
#define REVIVE_REACH 0.7f   // (2 m was too far for the paddles - the user)
#define IN_GADGET2   0x33ebbc17   // kit slot entry 5's item out (the defib)
typedef struct Downed { char *player; int team; float pos[3]; unsigned at; int medic; char *so; unsigned shockAt; } Downed;
static Downed g_downed[64];
static char *g_dnPl[128], *g_dnSo[128]; static float g_dnPos[128][3]; static int g_dnVeh[128];
static int g_reviving[MAX_BOTS]; static Downed *g_revTarget[MAX_BOTS]; static unsigned g_revStep[MAX_BOTS], g_revAt[MAX_BOTS], g_revUntil[MAX_BOTS];
static void end_revive(int i, const char *why)
{
    BotDrive *d = DRIVE(i); char bn[40];
    if (g_revTarget[i] && g_revTarget[i]->medic == i + 1) g_revTarget[i]->medic = 0;
    g_reviving[i] = 0; g_revTarget[i] = NULL; g_aimPtOn[i] = 0; g_stopNear[i] = 0;
    d->aimOn = 0; d->nact = 0; d->mode = 0; d->manual = 0; d->fwd = d->turn = d->strafe = 0;
    g_inject[i].hash[0] = IN_PRIMARY; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame;   // primary out again
    bot_log("revive: %s stops (%s)", player_name(H->bots[i], bn, sizeof bn), why);
}
static int g_ragWatch;   // "ragwatch on": log the dead soldier's position fields for 3 s after each death (where is the ragdoll?)
static void downed_tick(void)
{
    if (g_ragWatch && H->frame % 15 == 0)
        for (int q = 0; q < 64; q++) {
            Downed *e = &g_downed[q];
            if (!e->player || !e->so || H->frame - e->at > 180) continue;
            float a[3] = {0}, b[3] = {0}, c[3] = {0}, *ph = soldier_phys_pos(e->so);
            safe_read(e->so + 0x1100, a, 12); safe_read(e->so + 0x1140, b, 12); safe_read(e->so + 0x11c0, c, 12);
            bot_log("ragwatch +%.2fs: 1100 %.2f %.2f %.2f | 1140 %.2f %.2f %.2f | 11c0 %.2f %.2f %.2f | phys %.2f %.2f %.2f", (H->frame - e->at) / 60.0f,
                    a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2], ph ? ph[0] : 0, ph ? ph[1] : 0, ph ? ph[2] : 0);
        }
    if (H->frame % 3) return;
    char *pl[128]; int n = all_players(pl, 128);
    for (int k = 0; k < 128; k++) {
        char *p = k < n ? pl[k] : NULL;
        if (p != g_dnPl[k]) { g_dnPl[k] = p; g_dnSo[k] = NULL; }
        if (!p) continue;
        char *so = player_soldier(p);
        if (so) {
            if (!g_dnSo[k])   // just came back: was it a revive at the body?
                for (int q = 0; q < 64; q++) {
                    Downed *e = &g_downed[q];
                    float sp[3];
                    if (e->player != p || !safe_read(so + OFF_SOLDIER_POS, sp, 12)) continue;
                    char nm[40];
                    float dd = (sp[0] - e->pos[0]) * (sp[0] - e->pos[0]) + (sp[2] - e->pos[2]) * (sp[2] - e->pos[2]);
                    int shocked = e->shockAt && H->frame - e->shockAt < 5 * 60;   // (a squad spawn near the body is not a revive)
                    bot_log("revive: %s is back %s", player_name(p, nm, sizeof nm), shocked && dd < 100 ? "up - REVIVED by a medic" : dd < 100 ? "near its body (spawned on a mate)" : "(redeployed)");
                }
            for (int q = 0; q < 64; q++) if (g_downed[q].player == p) g_downed[q].player = NULL;
            safe_read(so + OFF_SOLDIER_POS, g_dnPos[k], 12);
            g_dnSo[k] = so; g_dnVeh[k] = player_vehicle(p) != NULL;
            continue;
        }
        if (g_dnSo[k]) {   // its soldier just went away: down here (not if it was in a vehicle)
            char *deadSo = g_dnSo[k];
            g_dnSo[k] = NULL;
            if (g_dnVeh[k]) continue;
            int q = 0;
            for (int r = 0; r < 64; r++) if (!g_downed[r].player || H->frame - g_downed[r].at > DOWNED_WINDOW_FRAMES + 120) { q = r; break; }
            g_downed[q].player = p; g_downed[q].team = player_team(p); memcpy(g_downed[q].pos, g_dnPos[k], 12); g_downed[q].at = H->frame; g_downed[q].medic = 0;
            g_downed[q].so = deadSo;
            char nm[40]; bot_log("revive: %s is down at %.0f %.0f", player_name(p, nm, sizeof nm), g_dnPos[k][0], g_dnPos[k][2]);
        }
    }
}
static int bot_wait_revive(char *pl)   // a dead bot stays down 3 s, the whole window while a medic is on the way
{
    for (int q = 0; q < 64; q++) {
        Downed *e = &g_downed[q];
        if (e->player != pl) continue;
        unsigned t = H->frame - e->at;
        return t < 180 || (e->medic && t < DOWNED_WINDOW_FRAMES);
    }
    return 0;
}
static void revive_tick(void)
{
    char bn[40], tn[40];
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *so = player_soldier(H->bots[i]);
        float me[3];
        if (g_reviving[i]) {
            Downed *e = g_revTarget[i];
            if (!so || !e || !e->player) { end_revive(i, !so ? "it died" : "they are back up / gone"); continue; }
            if (H->frame > e->at + DOWNED_WINDOW_FRAMES) { end_revive(i, "too late"); continue; }
            if (!safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
            float dx = e->pos[0] - me[0], dz = e->pos[2] - me[2], dist = sqrtf(dx * dx + dz * dz);
            if (dist > REVIVE_REACH + 0.3f && !g_revStep[i]) { d->mode = 1; d->tx = e->pos[0]; d->tz = e->pos[2]; g_stopNear[i] = REVIVE_REACH; continue; }   // run there
            g_stopNear[i] = 0;
            d->mode = 0; d->fwd = d->strafe = 0;
            d->aimOn = 1; d->aimAt[0] = 0; g_aimPtOn[i] = 2; memcpy(g_aimPt[i], e->pos, 12);   // face the body, look well down (BF3)
            if (!g_revStep[i]) {   // defib out
                g_inject[i].hash[0] = IN_GADGET2; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame;
                g_revStep[i] = 1; g_revAt[i] = H->frame + 60;
                bot_log("revive: %s at %s's body, defib out", player_name(H->bots[i], bn, sizeof bn), player_name(e->player, tn, sizeof tn));
            } else if (H->frame >= g_revAt[i]) {
                if (g_revStep[i] == 1 || g_revStep[i] == 3) { g_revStep[i] = 2; g_revAt[i] = H->frame + 60; }   // hold 1 s (charge)
                else {   // let go: shock - and the revive itself (the server only revives on the medic CLIENT's message, which a bot
                    // cannot send: so BotMod calls what that message's handler ends in - 0x1411c88a0(dead soldier, reviver, health)
                    // = [soldier +0x1f0] (health component) vt+0x1f8 revive. Only on a dead soldier object that is still a soldier.)
                    g_revStep[i] = 3; g_revAt[i] = H->frame + 20;
                    char *ds = e->so; float bp[3];
                    // DISABLED 2026-11-04 18:12: the server died ~30 s after the first shocks (engine fatal error, "Unknown type" in the
                    // stack - suspect a half-revived soldier's replication). Re-enable only with a proper man-down revive path.
                    if (g_reviveCall && ds && rd64(ds) == (uint64_t)EXE(VT_SOLDIER_OBJ) && rd64(ds + 0x1f0) && !player_soldier(e->player) && safe_read(ds + OFF_SOLDIER_POS, bp, 12) &&
                        (bp[0] - me[0]) * (bp[0] - me[0]) + (bp[2] - me[2]) * (bp[2] - me[2]) < 3.0f * 3.0f) {
                        ((void (*)(void *, void *, float))EXE(0x011c88a0))(ds, H->bots[i], 1.0f);
                        e->shockAt = H->frame;
                        bot_log("revive: %s shocks %s", player_name(H->bots[i], bn, sizeof bn), player_name(e->player, tn, sizeof tn));
                    }
                }
            }
            if (H->frame - d->swapAt > 20 && g_inject[i].n && g_inject[i].hash[0] == IN_GADGET2) g_inject[i].n = 0;
            d->act[0] = ACT_CROUCH; d->nact = 1;                              // kneel at the body (the user)
            if (g_revStep[i] == 2) { d->act[1] = ACT_FIRE; d->nact = 2; }
            continue;
        }
        // a free Medic with a defib: the nearest team mate down within REVIVE_RANGE (not one another medic has)
        if (!so || H->frame % 15 != (unsigned)i % 15 || d->manual || g_giveOn[i] || player_vehicle(H->bots[i])) continue;   // (a fight does not stop it - BF3)
        if (!kit_gadget_action(H->bots[i], "defib") || !safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
        Downed *best = NULL; float bd = REVIVE_RANGE;
        for (int q = 0; q < 64; q++) {
            Downed *e = &g_downed[q];
            if (!e->player || e->player == H->bots[i] || e->team != player_team(H->bots[i]) || e->medic || H->frame - e->at > DOWNED_WINDOW_FRAMES - 120) continue;
            float dx = e->pos[0] - me[0], dz = e->pos[2] - me[2], dist = sqrtf(dx * dx + dz * dz);
            if (dist < bd) { bd = dist; best = e; }
        }
        if (!best) continue;
        best->medic = i + 1; g_revTarget[i] = best; g_reviving[i] = 1; g_revStep[i] = 0;
        d->enemy = NULL; d->aimOn = 0;
        d->on = 1; d->manual = 1; d->mode = 1; d->tx = best->pos[0]; d->tz = best->pos[2]; d->nact = 0;
        bot_log("revive: %s runs to revive %s (%.0f m, down %.1f s ago)", player_name(H->bots[i], bn, sizeof bn), player_name(best->player, tn, sizeof tn),
                bd, (H->frame - best->at) / 60.0f);
    }
}

// ---- Class gadgets placed on arrival at a flag (BF3 place_class_gadget): never within 15 m of its own last one; a Recon a
// T-UGS where the team has none within 30 m (its old one is replaced), else a claymore; a Support claymores - at most 2 a
// life, none within 12 m of a team mate's. (BF3's Engineers laid AT mines on roads: BF4 Engineers carry the repair tool +
// launcher instead.) Placing: the gadget out (entry 2: input 33ebbc16, entry 5: 33ebbc17), fire 0.5 s later, the primary
// again (twice more - BF3: the placing animation ate the first switch). ----
#define GADGET_MAX 192
static struct { unsigned char kind, team; short owner; float x, z; } g_gadgets[GADGET_MAX];   // kind 1 T-UGS, 2 claymore
static int g_claymores[MAX_BOTS], g_tugs[MAX_BOTS], g_mines[MAX_BOTS];
static float g_lastGadgetPos[MAX_BOTS][2];
static char *g_gadgetSoldier[MAX_BOTS];      // the life the counters belong to
static unsigned g_placeAt[MAX_BOTS], g_placeHash[MAX_BOTS];
static int gadget_near(int kind, int team, const float *p, float r)
{
    for (int k = 0; k < GADGET_MAX; k++)
        if (g_gadgets[k].kind == kind && g_gadgets[k].team == team && (g_gadgets[k].x - p[0]) * (g_gadgets[k].x - p[0]) + (g_gadgets[k].z - p[2]) * (g_gadgets[k].z - p[2]) < r * r) return 1;
    return 0;
}
static void gadget_add(int kind, int team, int owner, const float *p)
{
    int at = -1;
    for (int k = 0; k < GADGET_MAX && at < 0; k++) if (!g_gadgets[k].kind) at = k;
    if (at < 0) at = rand() % GADGET_MAX;
    g_gadgets[at].kind = (unsigned char)kind; g_gadgets[at].team = (unsigned char)team; g_gadgets[at].owner = (short)owner; g_gadgets[at].x = p[0]; g_gadgets[at].z = p[2];
}
static int g_rushAtt; static int is_rush_mode(void);
static void place_class_gadget(int i, char *so)
{
    float me[3];
    if (!safe_read(so + OFF_SOLDIER_POS, me, 12)) return;
    float dx = me[0] - g_lastGadgetPos[i][0], dz = me[2] - g_lastGadgetPos[i][1];
    if (dx * dx + dz * dz < 15.0f * 15.0f) return;   // already placed something around here
    char *pl = H->bots[i], nm[40];
    int team = player_team(pl), kind = 0, act = 0;
    const char *what = NULL;
    if ((act = kit_gadget_action(pl, "/u_ugs")) && !gadget_near(1, team, me, 30.0f)) {
        for (int k = 0; k < GADGET_MAX; k++) if (g_gadgets[k].kind == 1 && g_gadgets[k].owner == i) g_gadgets[k].kind = 0;   // (its old one: replaced)
        g_tugs[i]++; what = "T-UGS"; kind = 1;
    } else if ((act = kit_gadget_action(pl, "/u_claymore")) && g_claymores[i] < 2 && !gadget_near(2, team, me, 12.0f)) { g_claymores[i]++; what = "claymore"; kind = 2; }
    else if ((act = kit_gadget_action(pl, "/u_m15")) && g_mines[i] < 2 && !gadget_near(3, team, me, 15.0f)) {   // AT mine: only where vehicles drive
        float rp[3];
        if (g_nav && g_driveMask && nav_mask_nearest(g_nav, g_driveMask, me[0], me[2], 3.0f, rp)) { g_mines[i]++; what = "AT mine"; kind = 3; }
    }
    if (!what) return;
    gadget_add(kind, team, i, me);
    g_lastGadgetPos[i][0] = me[0]; g_lastGadgetPos[i][1] = me[2];
    g_placeAt[i] = H->frame; g_placeHash[i] = act == 14 ? 0x33ebbc17u : 0x33ebbc16u;
    bot_log("brain: %s places a %s at (%.1f, %.1f)", player_name(pl, nm, sizeof nm), what, me[0], me[2]);
}
static void gadget_tick(void)
{
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *so = player_soldier(H->bots[i]);
        if (so != g_gadgetSoldier[i]) {   // a new life: new counters; its gadgets from the old one are gone
            g_gadgetSoldier[i] = so; g_claymores[i] = g_tugs[i] = g_mines[i] = 0; g_placeAt[i] = 0; g_lastGadgetPos[i][0] = g_lastGadgetPos[i][1] = 1e9f;
            for (int k = 0; k < GADGET_MAX; k++) if (g_gadgets[k].kind && g_gadgets[k].owner == i) g_gadgets[k].kind = 0;
        }
        if (!so) continue;
        if (g_placeAt[i]) {   // placing: gadget out, fire, primary (x3)
            unsigned t = H->frame - g_placeAt[i];
            if (t == 0) { g_inject[i].hash[0] = g_placeHash[i]; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame; }
            if (t == 20) g_inject[i].n = 0;
            if (t >= 50 && t < 70) { d->nact = 1; d->act[0] = ACT_FIRE; }
            if (t == 70) d->nact = 0;
            if (t == 110 || t == 200 || t == 330) { g_inject[i].hash[0] = IN_PRIMARY; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame; }
            if (t == 130 || t == 220 || t == 350) g_inject[i].n = 0;
            if (t > 360) g_placeAt[i] = 0;
            continue;
        }
        // arrived at its flag (objective mode, inside the capture radius), not busy
        if (d->mode != 3 || d->manual || d->enemy || g_giveOn[i] || g_reviving[i] || player_vehicle(H->bots[i]) || (H->frame + i) % 30) continue;
        if (is_rush_mode() && player_team(H->bots[i]) == g_rushAtt) continue;   // (BF3 Rush: the defenders lay theirs by their M-COM)
        float me[3];
        if (!safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
        if ((me[0] - d->tx) * (me[0] - d->tx) + (me[2] - d->tz) * (me[2] - d->tz) < 6.0f * 6.0f) place_class_gadget(i, so);
    }
}

// ---- Falling (BF3 fall_tick): a bot in free fall (out of a helicopter, off a cliff or a tower) pulls its chute. Vertical
// speed from the position every frame; past FALL_CHUTE_SPEED it presses the chute key (BF4: jump in the air), again 0.75 s
// later if it is not slowing down - never toggling an open chute shut. In the air it glides for the nearest flag its team
// does not own (else the nearest of ours); landed (15 frames not falling) -> back to the brain. ----
#define FALL_CHUTE_SPEED 20.0f   // m/s down: free fall reaches 40+, an open chute ~13 (jumps and ledges never get there)
static float g_fallLastY[MAX_BOTS], g_fallVy[MAX_BOTS], g_fallPressVy[MAX_BOTS];
static char *g_fallSoldier[MAX_BOTS];
static unsigned g_fallPressAt[MAX_BOTS];
static int g_fallLanded[MAX_BOTS];
static unsigned char g_chuteOpen[MAX_BOTS];
static int flag_pos(int k, float *p);
static int flag_ours(int k, int team);
static void fall_tick(void)
{
    char nm[40];
    for (int i = 0; i < H->botCount; i++) {
        char *pl = H->bots[i], *so = player_soldier(pl);
        BotDrive *d = DRIVE(i);
        float me[3];
        if (!so || player_vehicle(pl) || !safe_read(so + OFF_SOLDIER_POS, me, 12)) { g_fallSoldier[i] = NULL; g_fallPressAt[i] = 0; g_gliding[i] = 0; g_chuteOpen[i] = 0; continue; }
        if (g_fallSoldier[i] != so) { g_fallSoldier[i] = so; g_fallLastY[i] = me[1]; g_fallVy[i] = 0; continue; }
        float vy = (me[1] - g_fallLastY[i]) * 60.0f;
        g_fallLastY[i] = me[1];
        g_fallVy[i] = 0.6f * g_fallVy[i] + 0.4f * vy;
        if (!g_gliding[i] && g_fallVy[i] < -FALL_CHUTE_SPEED) {
            g_gliding[i] = 1; g_fallLanded[i] = 0;
            d->enemy = NULL; d->aimOn = 0; d->nact = 0;
            bot_log("fall: %s is falling (%.0f m/s) - chute", player_name(pl, nm, sizeof nm), -g_fallVy[i]);
        }
        if (!g_gliding[i]) continue;
        if (g_inject[i].n == 3 && g_inject[i].hash[0] == 0xc145a117u && H->frame - g_fallPressAt[i] >= 6) g_inject[i].n = 0;   // (key held 0.1 s)
        int since = (int)(H->frame - g_fallPressAt[i]);
        if (g_fallPressAt[i] && g_fallVy[i] > g_fallPressVy[i] + 8.0f) g_chuteOpen[i] = 1;   // slowed right down: it is open
        int first = !g_fallPressAt[i], retry = g_fallPressAt[i] && since >= 45 && g_fallVy[i] <= g_fallPressVy[i] + 1.0f;
        if (!g_chuteOpen[i] && (first || retry) && g_fallVy[i] < -FALL_CHUTE_SPEED) {
            g_fallPressAt[i] = H->frame; g_fallPressVy[i] = g_fallVy[i];
            // the chute key: the user's Space in the air sent these three together (inwatch, 2026-11-04 16:49)
            g_inject[i].hash[0] = 0xc145a117u; g_inject[i].hash[1] = 0x3ad36df4u; g_inject[i].hash[2] = 0x3ca9660au;
            g_inject[i].val[0] = g_inject[i].val[1] = g_inject[i].val[2] = 1; g_inject[i].n = 3; d->swapAt = H->frame;
        }
        g_fallLanded[i] = g_fallVy[i] > -1.0f ? g_fallLanded[i] + 1 : 0;
        if (g_fallLanded[i] >= 15) {   // on the ground again
            g_gliding[i] = 0; g_fallPressAt[i] = 0; g_chuteOpen[i] = 0;
            d->mode = 0; d->manual = 0; d->fwd = d->turn = 0;
            bot_log("fall: %s landed at (%.0f, %.0f) - picking an objective from here", player_name(pl, nm, sizeof nm), me[0], me[2]);
            continue;
        }
        // glide: face the flag and push forward
        float best = 1e30f, tx = me[0], tz = me[2], fp[3]; int team = player_team(pl), found = 0;
        for (int pass = 0; pass < 2 && !found; pass++)
            for (int k = 0; k < g_flagN; k++) {
                if (!flag_pos(k, fp) || (pass == 0) == flag_ours(k, team)) continue;
                float dd = (fp[0] - me[0]) * (fp[0] - me[0]) + (fp[2] - me[2]) * (fp[2] - me[2]);
                if (dd < best) { best = dd; tx = fp[0]; tz = fp[2]; found = 1; }
            }
        if (!found) { d->on = 1; d->manual = 1; d->mode = 0; d->fwd = 1.0f; d->turn = 0; continue; }   // (no flags - TDM / Obliteration: straight on; "goto" its own spot logged 60x a second)
        d->on = 1; d->manual = 1; d->mode = 1; d->tx = tx; d->tz = tz;
    }
}

// ---- Engineer rockets (BF3 rocket_scan / rocket_tick): an Engineer (or Pilot) with an RPG-7 / SMAW, not busy, engages the
// nearest occupied enemy vehicle on the ground within ROCKET_RANGE it can see (the hull itself in the way is fine): stands,
// launcher out (kit entry 5: input 33ebbc17), aims ROCKET_HULL_HEIGHT above the ground under it, leads a moving one
// (ROCKET_SPEED), lifts long shots, fires when within ROCKET_AIM_TOLERANCE, reloads, up to ROCKET_MAX_SHOTS; 30 s at most;
// ROCKET_COOLDOWN after. Vehicle position = vehicle +0x23b0 (VERIFIED on a helicopter, 2026-11-04); "occupied by an enemy"
// = an enemy player whose controllable it is (BF3 also wanted it spotted first - BF4 spotting not found yet). ----
#define ROCKET_RANGE         150.0f
// BF3 (a Support's RPG / SMAW; in BF4 the rocket is the Engineer's): a helicopter too - only one all but hovering (under 5 m/s),
// within 200 m; dropped when it speeds up past twice that
#define HELI_ROCKET_RANGE     200.0f
#define HELI_ROCKET_MAX_SPEED 5.0f
static int vehicle_is_heli(char *v);
#define ROCKET_SPEED         200.0f
#define ROCKET_MAX_SHOTS     3
#define ROCKET_AIM_TOLERANCE 0.035f
#define ROCKET_RELOAD_FRAMES (4 * 60)
#define ROCKET_HULL_HEIGHT   0.7f
#define ROCKET_DROP_START    80.0f
#define ROCKET_COOLDOWN      (6 * 60)
#define OFF_VEHICLE_POS      0x23b0
static char *g_rocketVeh[MAX_BOTS];
static unsigned g_rocketStep[MAX_BOTS], g_rocketAt[MAX_BOTS], g_rocketUntil[MAX_BOTS], g_rocketCool[MAX_BOTS], g_rocketShots[MAX_BOTS], g_rocketLastAt[MAX_BOTS];
static float g_rocketLast[MAX_BOTS][3];
static unsigned g_rocketHash[MAX_BOTS];
// The vehicle's transform, read the way its vt+0xb8 getTransform (0xbf9740) does - no call (calling it on a pooled / dead
// vehicle object crashed the server, 2026-11-04 17:29): t = [veh +0x38], matrix at t + (byte[t+9] + 2*byte[t+0xa]) * 32 + 0x10
// (rows right / up / forward, then the position). (+0x23b0 only held for some vehicles.)
static int vehicle_transform_raw(char *veh, float *m16);
static int vehicle_transform(char *veh, float *m16)
{
    static unsigned at = 0xffffffffu; static char *cv[256]; static float cm[256][16]; static int ok[256], cn;
    if (!g_mainTid || GetCurrentThreadId() != g_mainTid) return vehicle_transform_raw(veh, m16);
    if (at != H->frame) { at = H->frame; cn = 0; }
    for (int k = 0; k < cn; k++) if (cv[k] == veh) { if (ok[k]) memcpy(m16, cm[k], 64); return ok[k]; }
    int r = vehicle_transform_raw(veh, m16);
    if (cn < 256) { cv[cn] = veh; ok[cn] = r; if (r) memcpy(cm[cn], m16, 64); cn++; }
    return r;
}
static int vehicle_transform_raw(char *veh, float *m16)
{
    char *t = veh ? (char *)rd64(veh + 0x38) : NULL;
    unsigned char ix[2];
    if (!t || !safe_read(t + 9, ix, 2)) return 0;
    if (!safe_read(t + (ix[0] + 2 * ix[1]) * 32 + 0x10, m16, 64)) return 0;
    return isfinite(m16[12]) && isfinite(m16[14]) && fabsf(m16[12]) < 1e5f && fabsf(m16[14]) < 1e5f;
}
static int vehicle_pos(char *veh, float *p) { float m[16]; if (!vehicle_transform(veh, m)) return 0; p[0] = m[12]; p[1] = m[13]; p[2] = m[14]; return p[0] != 0 || p[2] != 0; }
static char *vehicle_enemy_driver(char *veh, int team)   // an enemy in it (NULL = none: empty or ours)
{
    char *pl[128]; int n = all_players(pl, 128);
    for (int k = 0; k < n; k++) if (player_vehicle(pl[k]) == veh && player_team(pl[k]) == 3 - team) return pl[k];
    return NULL;
}
static int vehicle_on_ground(const float *vp) { float gp[3]; return !g_nav || g_navBuilding || (nav_snap(g_nav, vp[0], vp[1], vp[2], gp) && fabsf(gp[1] - vp[1]) < 4.0f); }
static void end_rocket(int i, const char *why)
{
    BotDrive *d = DRIVE(i); char nm[40];
    g_rocketVeh[i] = NULL; g_rocketCool[i] = H->frame + ROCKET_COOLDOWN; g_aimPtOn[i] = 0;
    d->aimOn = 0; d->nact = 0; d->manual = 0; d->mode = 0;
    g_inject[i].hash[0] = IN_PRIMARY; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame;   // rifle back out
    bot_log("rocket: %s stops (%s)", player_name(H->bots[i], nm, sizeof nm), why);
}
static void rocket_tick(void)
{
    char nm[40];
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *pl = H->bots[i], *so = player_soldier(pl);
        float me[3], vp[3];
        if (g_rocketVeh[i]) {
            char *veh = g_rocketVeh[i];
            if (!so || player_vehicle(pl)) { end_rocket(i, "it died"); continue; }
            if (H->frame > g_rocketUntil[i]) { end_rocket(i, "took too long"); continue; }
            if (!vehicle_pos(veh, vp) || !vehicle_enemy_driver(veh, player_team(pl))) { end_rocket(i, "no longer a threat"); continue; }
            if (g_inject[i].n && g_inject[i].hash[0] == g_rocketHash[i] && H->frame - d->swapAt > 20) g_inject[i].n = 0;
            safe_read(so + OFF_SOLDIER_POS, me, 12);
            float eye[3] = {me[0], me[1] + 1.6f, me[2]}, aim[3] = {vp[0], vp[1], vp[2]}, gp[3];
            if (g_nav && !g_navBuilding && nav_snap(g_nav, vp[0], vp[1] - 1.5f, vp[2], gp) && gp[1] <= vp[1] + 0.5f) aim[1] = gp[1] + ROCKET_HULL_HEIGHT;
            float dist = sqrtf((aim[0] - eye[0]) * (aim[0] - eye[0]) + (aim[1] - eye[1]) * (aim[1] - eye[1]) + (aim[2] - eye[2]) * (aim[2] - eye[2]));
            int heli = vehicle_is_heli(g_rocketVeh[i]);
            if (dist > (heli ? HELI_ROCKET_RANGE : ROCKET_RANGE) * 1.2f) { end_rocket(i, "out of range"); continue; }
            if (heli && vehicle_speed(g_rocketVeh[i]) > 2.0f * HELI_ROCKET_MAX_SPEED) { end_rocket(i, "the helicopter moved off"); continue; }
            if (g_rocketLastAt[i] && H->frame > g_rocketLastAt[i]) {   // lead a moving one
                float dt = (H->frame - g_rocketLastAt[i]) / 60.0f, fly = dist / ROCKET_SPEED;
                for (int a = 0; a < 3; a += 2) aim[a] += (vp[a] - g_rocketLast[i][a]) / dt * fly;
            }
            memcpy(g_rocketLast[i], vp, 12); g_rocketLastAt[i] = H->frame;
            float dh = sqrtf((aim[0] - eye[0]) * (aim[0] - eye[0]) + (aim[2] - eye[2]) * (aim[2] - eye[2]));
            if (dh > ROCKET_DROP_START) aim[1] += (dh - ROCKET_DROP_START) * 0.0004f * dh;   // lift only for long shots (BF3: +0.0004 rad / m)
            d->on = 1; d->manual = 1; d->mode = 0; d->fwd = d->strafe = 0; d->aimOn = 1; d->aimAt[0] = 0;
            g_aimPtOn[i] = 1; g_aimPt[i][0] = aim[0]; g_aimPt[i][1] = aim[1] - 0.2f; g_aimPt[i][2] = aim[2];   // (point aim adds 0.2 m)
            if (g_rocketStep[i] == 0) { g_inject[i].hash[0] = g_rocketHash[i]; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame; g_rocketStep[i] = 1; g_rocketAt[i] = H->frame + 72; continue; }   // launcher up
            d->nact = 0;
            if (H->frame < g_rocketAt[i]) continue;
            if (g_rocketStep[i] == 2) {   // reloaded
                if (g_rocketShots[i] >= ROCKET_MAX_SHOTS) { end_rocket(i, "fired enough"); continue; }
                float hit[3], nr[3];
                if (ray_hit(eye, aim, hit, nr) > 0 && (hit[0] - aim[0]) * (hit[0] - aim[0]) + (hit[2] - aim[2]) * (hit[2] - aim[2]) > 4.0f * 4.0f) { end_rocket(i, "lost sight"); continue; }
                g_rocketStep[i] = 1;
            }
            float yaw, pitch, wy = atan2f(aim[0] - eye[0], aim[2] - eye[2]), wp = atan2f(aim[1] - eye[1], dh);
            if (!safe_read(so + OFF_SOLDIER_YAW, &yaw, 4) || !safe_read(so + OFF_SOLDIER_PITCH, &pitch, 4)) continue;
            float yerr = fmodf(fabsf(wy - yaw), 6.2831853f); if (yerr > 3.14159265f) yerr = 6.2831853f - yerr;
            if (yerr < ROCKET_AIM_TOLERANCE && fabsf(wp - pitch) < ROCKET_AIM_TOLERANCE) {
                d->nact = 1; d->act[0] = ACT_FIRE;
                g_rocketShots[i]++; g_rocketStep[i] = 2; g_rocketAt[i] = H->frame + ROCKET_RELOAD_FRAMES;
                bot_log("rocket: %s fires rocket %u at %.0f m", player_name(pl, nm, sizeof nm), g_rocketShots[i], dist);
            }
            continue;
        }
        // look for one (twice a second): an Engineer / Pilot with a launcher, free
        if (!so || (H->frame + i) % 30 || H->frame < g_rocketCool[i] || d->manual || g_giveOn[i] || g_reviving[i] || g_placeAt[i] || g_gliding[i] || player_vehicle(pl)) continue;
        int la = kit_gadget_action(pl, "/u_rpg7"); if (!la) la = kit_gadget_action(pl, "/u_smaw");
        if (!la) continue;
        if (!safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
        char *best = NULL; float bd = ROCKET_RANGE;
        char *pls[128]; int n = all_players(pls, 128), team = player_team(pl);
        for (int k = 0; k < n; k++) {
            char *veh = player_vehicle(pls[k]);
            if (!veh || player_team(pls[k]) != 3 - team || !vehicle_pos(veh, vp)) continue;
            float dd = sqrtf((vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2]));
            if (!vehicle_on_ground(vp)) {   // in the air: a hovering helicopter within 200 m only
                if (!vehicle_is_heli(veh) || vehicle_speed(veh) > HELI_ROCKET_MAX_SPEED) continue;
                dd = sqrtf(dd * dd + (vp[1] - me[1]) * (vp[1] - me[1]));
                if (dd >= HELI_ROCKET_RANGE || dd >= bd + (HELI_ROCKET_RANGE - ROCKET_RANGE)) continue;
            } else if (dd >= bd) continue;
            float eye[3] = {me[0], me[1] + 1.6f, me[2]}, aim[3] = {vp[0], vp[1] + 1.0f, vp[2]}, hit[3], nr[3];
            if (ray_hit(eye, aim, hit, nr) > 0 && (hit[0] - aim[0]) * (hit[0] - aim[0]) + (hit[1] - aim[1]) * (hit[1] - aim[1]) + (hit[2] - aim[2]) * (hit[2] - aim[2]) > 16.0f) continue;
            bd = dd; best = veh;
        }
        if (!best) continue;
        g_rocketHash[i] = la == 14 ? 0x33ebbc17u : 0x33ebbc16u;   // the launcher's slot: entry 5 / entry 2
        g_rocketVeh[i] = best; g_rocketStep[i] = 0; g_rocketShots[i] = 0; g_rocketUntil[i] = H->frame + 30 * 60; g_rocketLastAt[i] = 0;
        d->enemy = NULL; g_hold[i] = 0;
        bot_log("rocket: %s engages an enemy vehicle %.0f m away", player_name(pl, nm, sizeof nm), bd);
    }
}

// ---- Vehicle kinds by name (BF3 vehicle_nation / kinds, with BF4's names - ID_P_VNAME_<name>) ----
enum { VK_NONE, VK_TANK, VK_IFV, VK_AA, VK_LIGHT, VK_BOAT, VK_ATTACK_HELI, VK_TRANSPORT_HELI, VK_JET, VK_STATIC };
static const char *const kVKName[] = {"?", "tank", "IFV", "mobile AA", "light", "boat", "attack heli", "transport heli", "jet", "static"};
static int vehicle_kind(char *v);
static int vehicle_is_heli(char *v) { int k = vehicle_kind(v); return k == VK_ATTACK_HELI || k == VK_TRANSPORT_HELI; }
static int vehicle_kind(char *v)
{
    char nm[48]; vehicle_name(v, nm, sizeof nm);
    static const struct { const char *p; int k; } t[] = {
        {"M1ABRAMS", VK_TANK}, {"T90", VK_TANK}, {"TYPE99", VK_TANK}, {"ZTZ99", VK_TANK}, {"M1A", VK_TANK},
        {"LAV25", VK_IFV}, {"BTR", VK_IFV}, {"ZBD", VK_IFV}, {"BMP", VK_IFV}, {"AAV", VK_IFV}, {"STRYKER", VK_IFV},
        {"LAVAD", VK_AA}, {"9K22", VK_AA}, {"TUNGUSKA", VK_AA}, {"TYPE95", VK_AA}, {"PGZ", VK_AA},
        {"AH1Z", VK_ATTACK_HELI}, {"MI28", VK_ATTACK_HELI}, {"Z10", VK_ATTACK_HELI},
        {"UH1Y", VK_TRANSPORT_HELI}, {"KA60", VK_TRANSPORT_HELI}, {"Z9", VK_TRANSPORT_HELI}, {"Z11", VK_TRANSPORT_HELI}, {"AH6", VK_TRANSPORT_HELI}, {"LITTLEBIRD", VK_TRANSPORT_HELI},
        {"F35", VK_JET}, {"F18", VK_JET}, {"A10", VK_JET}, {"SU25", VK_JET}, {"SU35", VK_JET}, {"SU50", VK_JET}, {"PAKFA", VK_JET}, {"J20", VK_JET}, {"J11", VK_JET}, {"Q5", VK_JET},
        {"RIB", VK_BOAT}, {"PWC", VK_BOAT}, {"RCB", VK_BOAT}, {"DV15", VK_BOAT}, {"PATROL", VK_BOAT},
        {"TOW", VK_STATIC}, {"KORNET", VK_STATIC}, {"HJ8", VK_STATIC}, {"CENTURION", VK_STATIC}, {"PANTSIR", VK_STATIC}, {"50CAL", VK_STATIC},
        {"M2", VK_STATIC}, {"KORD", VK_STATIC}, {"MORTAR", VK_STATIC}, {"HIMARS", VK_STATIC}, {"M142", VK_STATIC}, {"AA_", VK_STATIC},
        {"COUGAR", VK_LIGHT}, {"MRAP", VK_LIGHT}, {"SPM3", VK_LIGHT}, {"HUMVEE", VK_LIGHT}, {"GROWLER", VK_LIGHT}, {"VODNIK", VK_LIGHT}, {"TIGR", VK_LIGHT},
        {"QUAD", VK_LIGHT}, {"DIRTBIKE", VK_LIGHT}, {"SNOWMOBILE", VK_LIGHT}, {"DPV", VK_LIGHT}, {"BUGGY", VK_LIGHT}, {"FAV", VK_LIGHT}, {"ZFB05", VK_LIGHT},
        {"BJ2022", VK_LIGHT}, {"GAZ", VK_LIGHT}, {"SKIDLOADER", VK_LIGHT}, {"GOLF", VK_LIGHT}};
    for (unsigned k = 0; k < sizeof t / sizeof t[0]; k++) if (strstr(nm, t[k].p)) return t[k].k;
    return VK_NONE;
}
static int vehicle_team(char *v)   // by name: US side = team 1, RU / CN = team 2 (BF3 vehicle_nation); 0 = either
{
    char nm[48]; vehicle_name(v, nm, sizeof nm);
    static const char *const us[] = {"M1ABRAMS", "M1A", "LAV", "AAV", "STRYKER", "AH1Z", "UH1Y", "AH6", "LITTLEBIRD", "F35", "F18", "A10", "COUGAR",
                                     "MRAP", "HUMVEE", "GROWLER", "RCB", "M142", "HIMARS", "CENTURION", "TOW", "M2", "DPV", "FAV"};
    static const char *const ru[] = {"T90", "TYPE99", "ZTZ99", "BTR", "ZBD", "BMP", "9K22", "TUNGUSKA", "TYPE95", "PGZ", "MI28", "Z10", "KA60", "Z9", "Z11",
                                     "SU25", "SU35", "SU50", "PAKFA", "J20", "J11", "Q5", "SPM3", "VODNIK", "TIGR", "PANTSIR", "KORNET", "HJ8", "KORD", "ZFB05", "BJ2022", "GAZ", "DV15"};
    for (unsigned k = 0; k < sizeof us / sizeof us[0]; k++) if (strstr(nm, us[k])) return 1;
    for (unsigned k = 0; k < sizeof ru / sizeof ru[0]; k++) if (strstr(nm, ru[k])) return 2;
    return 0;
}
static int vehicle_occupied(char *v)   // (the occupied set built once a frame: it was all players x every vehicle in per-tick loops - 3 ms a tick)
{
    static unsigned at = 0xffffffffu; static char *occ[128]; static int nocc;
    if (at != H->frame) {
        at = H->frame; nocc = 0;
        char *pl[128]; int n = all_players(pl, 128);
        for (int k = 0; k < n; k++) { char *pv = player_vehicle(pl[k]); if (pv && nocc < 128) occ[nocc++] = pv; }
    }
    for (int k = 0; k < nocc; k++) if (occ[k] == v) return 1;
    return 0;
}
static float vehicle_heading(char *v) { float m[16]; return vehicle_transform(v, m) ? atan2f(m[8], m[10]) : 0; }

// ---- Pilots (BF3): a Pilot takes its side's armour - seated straight into its pick at any range (BF3 pilot spawn) - and
// drives to its squad's flag over the tank mask with pure pursuit (look-ahead PP_LOOK on the route; more than 60 deg off ->
// pivot on the spot; no progress 4 s -> reverse 2 s and re-plan). Rides: the nearest free own-side tank / IFV, else a light
// vehicle (aircraft and boats when flying / sailing is ported). ----
#define PP_LOOK         14.0f
#define PILOT_ARRIVE    25.0f
static unsigned char *g_tankMask; static unsigned g_tankMaskFor;
// ---- Width survey (BF3: a tank kept trying to drive through an open-ended cargo container - flat, linked, "drivable"): every
// drivable node, 4 headings - rays 3 m out to each side at 1 m (hits beside a vehicle do not count); no heading with 4 m clear
// -> too narrow for a vehicle, off the drive / tank maps. Runs after the material survey; cached in BotMod_width_<key>.bin. ----
#define WIDTH_MIN_CLEAR 4.0f   // (an M1A2 is ~3.7 m wide)
static unsigned char *g_nodeNarrow; static unsigned g_widthFor; static int g_widthCursor = -1, g_widthApplied;
static void width_apply(void)
{
    int n = g_nav->w * g_nav->h * NAV_LAYERS, off = 0;
    for (int k = 0; k < n; k++) if (g_nodeNarrow[k]) {
        if (g_driveMask && g_driveMask[k]) { g_driveMask[k] = 0; off++; }
        if (g_tankMask && g_tankMaskFor == g_nav->serial && g_tankMask[k]) g_tankMask[k] = 0;
    }
    g_widthApplied = 1;
    bot_log("drive: %d drivable node(s) narrower than %.0f m (containers, alleys, doorways) - off the vehicle maps", off, WIDTH_MIN_CLEAR);
}
static void width_survey_tick(void)
{
    if (!g_nav || g_navBuilding || !g_driveMask || g_surveyFor != g_nav->serial || g_matCursor >= 0) return;
    int n = g_nav->w * g_nav->h * NAV_LAYERS;
    char path[128]; snprintf(path, sizeof path, "BotMod_width_%s.bin", g_navName);
    if (g_widthFor != g_nav->serial) {
        free(g_nodeNarrow); g_nodeNarrow = calloc((size_t)n, 1);
        g_widthFor = g_nav->serial; g_widthCursor = 0; g_widthApplied = 0;
        if (!g_nodeNarrow) { g_widthCursor = -1; return; }
        FILE *f = fopen(path, "rb"); int hdr[3];
        if (f) {
            if (fread(hdr, 4, 3, f) == 3 && hdr[0] == g_nav->w && hdr[1] == g_nav->h && hdr[2] == NAV_LAYERS && fread(g_nodeNarrow, 1, (size_t)n, f) == (size_t)n) {
                g_widthCursor = -1; bot_log("drive: vehicle widths loaded from %s", path); width_apply();
            }
            fclose(f);
        }
        return;
    }
    if (g_widthCursor < 0) { if (!g_widthApplied) width_apply(); return; }
    float vp[64][3]; int nv = 0;
    for (int k = 0; k < g_vregN && nv < 64; k++) if (vehicle_pos(g_vreg[k], vp[nv])) nv++;
    int keepM = g_rayMask, keepF = g_rayFlags, rays = 0;
    g_rayMask = 0xffff; g_rayFlags = 0x14;
    double t0 = (double)GetTickCount();
    static const float ax[4][2] = {{1, 0}, {0.7071f, 0.7071f}, {0, 1}, {-0.7071f, 0.7071f}};   // headings; the rays go across them
    for (; g_widthCursor < n && rays < 6000; g_widthCursor++) {
        if (!g_driveMask[g_widthCursor]) continue;
        float p[3], h[3], nr[3]; int wide = 0;
        nav_node_pos(g_nav, g_widthCursor, p);
        for (int a = 0; a < 4 && !wide; a++) {
            float px = -ax[a][1], pz = ax[a][0], w = 0;
            for (int sd = -1; sd <= 1; sd += 2) {
                float s0[3] = {p[0], p[1] + 1.0f, p[2]}, s1[3] = {p[0] + px * 3.0f * sd, p[1] + 1.0f, p[2] + pz * 3.0f * sd}, d = 3.0f;
                rays++;
                if (ray_hit(s0, s1, h, nr) > 0) {
                    int veh = 0;
                    for (int v = 0; v < nv && !veh; v++) if ((h[0] - vp[v][0]) * (h[0] - vp[v][0]) + (h[2] - vp[v][2]) * (h[2] - vp[v][2]) < 6.0f * 6.0f) veh = 1;
                    if (!veh) d = sqrtf((h[0] - s0[0]) * (h[0] - s0[0]) + (h[2] - s0[2]) * (h[2] - s0[2]));
                }
                w += d;
            }
            if (w >= WIDTH_MIN_CLEAR) wide = 1;
        }
        if (!wide) g_nodeNarrow[g_widthCursor] = 1;
        if ((double)GetTickCount() - t0 > 6) { g_widthCursor++; break; }
    }
    g_rayMask = keepM; g_rayFlags = keepF;
    if (H->frame % 600 == 0) bot_log("drive: %s width survey %d%%", g_navName, (int)(100.0 * g_widthCursor / n));
    if (g_widthCursor >= n) {
        g_widthCursor = -1;
        FILE *f = fopen(path, "wb");
        if (f) { int hdr[3] = {g_nav->w, g_nav->h, NAV_LAYERS}; fwrite(hdr, 4, 3, f); fwrite(g_nodeNarrow, 1, (size_t)n, f); fclose(f); }
        width_apply();
    }
}
static int squad_objective(int team, int squad, int *defend);
static int player_squad(char *pl);
static int vehicle_kind(char *v);
static float g_strike[32][3]; static unsigned g_strikeUntil[32]; static int g_strikeN; static int g_vstuckN[MAX_BOTS];   // stuck spots (BF3 striking)
static char *g_badVeh[16]; static unsigned g_badUntil[16]; static int g_badN;   // vehicles that made no progress (BF3 vehicle_mark_bad)
static float g_progPos[MAX_BOTS][3]; static unsigned g_progAt[MAX_BOTS];
static char *g_vusedV[VREG_MAX]; static unsigned g_vusedAt[VREG_MAX]; static int g_vusedN;   // when a vehicle last had someone in it
static unsigned vehicle_used_at(char *v) { for (int k = 0; k < g_vusedN; k++) if (g_vusedV[k] == v) return g_vusedAt[k]; return 0; }
static void vehicle_mark_used(char *v) { for (int k = 0; k < g_vusedN; k++) if (g_vusedV[k] == v) { g_vusedAt[k] = H->frame; return; } if (g_vusedN < VREG_MAX) { g_vusedV[g_vusedN] = v; g_vusedAt[g_vusedN++] = H->frame; } }
static int vehicle_bad(char *v) { for (int k = 0; k < 16; k++) if (g_badVeh[k] == v && H->frame < g_badUntil[k]) return 1; return 0; }
static float g_vpath[MAX_BOTS][96 * 3]; static int g_vpathN[MAX_BOTS], g_vpathK[MAX_BOTS];
static unsigned g_vpathAt[MAX_BOTS], g_vstuckAt[MAX_BOTS], g_vreverseUntil[MAX_BOTS], g_pilotRideAt[MAX_BOTS];
static float g_vlastPos[MAX_BOTS][3], g_vpathFor[MAX_BOTS][2];
// ---- Boats (BF3): water nodes connected all round = the boat mask (class 1 open water, 3 beach); the land is labelled by
// landmass - a goal on another landmass than the bot needs a boat (no dry walking route). ----
static unsigned char *g_boatMask; static int *g_landLab, *g_twoLab; static unsigned g_boatFor;
static void boat_maps(void)
{
    // (CRASH 2026-11-04 18:16: during a map change the old map's boat mask was kept while the new grid built - nav_landings then
    // walked it with the new grid's size and read off its end. Now: no grid / building / another grid -> drop them at once.)
    if (g_nav && !g_navBuilding && g_boatFor == g_nav->serial) return;
    free(g_boatMask); g_boatMask = NULL;
    if (g_landLab) HeapFree(GetProcessHeap(), 0, g_landLab);
    if (g_twoLab) HeapFree(GetProcessHeap(), 0, g_twoLab);
    g_landLab = g_twoLab = NULL; g_boatFor = 0;
    if (!g_nav || g_navBuilding) return;
    int n = 0; g_boatMask = nav_boat_mask(g_nav, &n); g_landLab = nav_land_labels(g_nav); g_twoLab = nav_twoway_labels(g_nav); g_boatFor = g_nav->serial;
    g_twoBig = 0;
    if (g_twoLab) {   // the biggest two-way area (a bot in a pocket it can drop out of reaches it)
        int nn = g_nav->w * g_nav->h * NAV_LAYERS, mx = 0; for (int k = 0; k < nn; k++) if (g_twoLab[k] > mx) mx = g_twoLab[k];
        int *cnt = calloc((size_t)mx + 1, sizeof(int));
        if (cnt) { for (int k = 0; k < nn; k++) cnt[g_twoLab[k]]++; for (int l = 1; l <= mx; l++) if (cnt[l] > cnt[g_twoBig]) g_twoBig = l; free(cnt); }
    }
    bot_log("boat: %d water node(s) for boats on %s", n, g_navName);
}
static int need_boat(const float *from, const float *to)
{
    boat_maps();
    if (!g_landLab) return 0;
    int a = nav_label_at(g_nav, g_landLab, from[0], from[1], from[2]), b = nav_label_at(g_nav, g_landLab, to[0], to[1], to[2]);
    return a > 0 && b > 0 && a != b;
}
// Where a boat goes for (gx, gz): the beach landing best for that goal (water side), else the goal itself.
static int boat_landing(const float *from, float gx, float gz, float *water)
{
    boat_maps();
    if (!g_boatMask) return 0;
    float w[12], l[12];
    int n = nav_landings(g_nav, g_boatMask, from[0], from[2], gx, gz, 2.0f, w, l, 4);
    if (n > 0) { memcpy(water, w, 12); return 1; }
    return 0;
}
// A walking goal on a patch the bot's area does not join (a roof / a sealed room near a flag - Golmud's E, D, F: 800 failed
// routes a minute) moves to the nearest point within 32 m on the bot's own area.
static int goal_fix(const float *pos, float *tx, float *ty, float *tz)
{
    boat_maps();
    if (!g_twoLab) return 0;
    int a = nav_node_label(g_nav, g_twoLab, pos[0], pos[1], pos[2]), b = nav_node_label(g_nav, g_twoLab, *tx, *ty, *tz);
    if (a <= 0 || a == b) return 0;
    for (int pass = 0; pass < 2; pass++, a = g_twoBig) {   // the bot's own area, then the biggest (it drops out of its pocket)
    if (pass && (!a || a == b)) break;
    for (float r = 2.0f; r <= 32.0f; r += 2.0f)
        for (int k = 0; k < 16; k++) {
            float x = *tx + r * cosf(k * 0.3927f), z = *tz + r * sinf(k * 0.3927f);
            if (!isnan(*ty) && nav_node_label(g_nav, g_twoLab, x, *ty, z) == a) { *tx = x; *tz = z; return 1; }
            if (nav_node_label(g_nav, g_twoLab, x, NAN, z) == a) { *tx = x; *ty = NAN; *tz = z; return 1; }
        }
    }
    return 0;
}
static const unsigned char *tank_mask(void)
{
    if (!g_nav || g_navBuilding) return NULL;
    if (g_tankMaskFor != g_nav->serial) {
        free(g_tankMask); int n = 0;
        g_tankMask = nav_tank_mask(g_nav, &n); g_tankMaskFor = g_nav->serial;
        if (g_tankMask && g_widthApplied && g_widthFor == g_nav->serial && g_nodeNarrow) { int nn = g_nav->w * g_nav->h * NAV_LAYERS; for (int k = 0; k < nn; k++) if (g_nodeNarrow[k]) g_tankMask[k] = 0; }   // (width survey done first)
        if (g_tankMask && g_treeDist && g_treeFor == g_nav->serial && g_treeCursor < 0) { int nn = g_nav->w * g_nav->h * NAV_LAYERS; for (int k = 0; k < nn; k++) if (g_tankMask[k] && g_treeDist[k] <= 25) g_tankMask[k] = 5; }
        bot_log("pilot: tank map %d node(s) on %s", n, g_navName);
    }
    return g_tankMask;
}
// ---- Tree survey (BF3, once per grid): trees are detail mesh, which the nav build never saw. 16 rays out from every dry walkable
// node at 1.5 m, 2.5 m long, with detail mesh on (BF4 ray flag 0x01, Frostbite's CheckDetailMesh); a hit the same ray without
// detail mesh does not have is vegetation (upright trunk: level normal). Per node the distance to the nearest trunk (dm):
// soldiers keep off nodes within 1.2 m (nav), vehicles get class 5 within 2.5 m. Cached in BotMod_trees_<key>.bin. ----
static int g_treeCount;
static void tree_apply(void)
{
    int n = g_nav->w * g_nav->h * NAV_LAYERS, k = 0;
    for (int i = 0; i < n; i++) if (g_treeDist[i] <= 25) {
        if (g_driveMask && g_driveMask[i]) { g_driveMask[i] = 5; k++; }
        if (g_tankMask && g_tankMaskFor == g_nav->serial && g_tankMask[i]) g_tankMask[i] = 5;
    }
    nav_set_tree_dist(g_nav, g_treeDist);
    bot_log("drive: %d drivable node(s) within 2.5 m of a tree - vehicles keep off them", k);
}
static void tree_tick(void)
{
    if (!g_nav || g_navBuilding || !g_driveMask || g_surveyFor != g_nav->serial || g_matCursor >= 0 || g_widthCursor >= 0) return;
    int n = g_nav->w * g_nav->h * NAV_LAYERS;
    char path[128]; snprintf(path, sizeof path, "BotMod_trees_%s.bin", g_navName);
    if (g_treeFor != g_nav->serial) {
        nav_set_tree_dist(NULL, NULL);
        free(g_treeDist); g_treeDist = malloc((size_t)n); g_treeFor = g_nav->serial; g_treeCount = 0;
        if (!g_treeDist) { g_treeCursor = -1; return; }
        memset(g_treeDist, 255, (size_t)n); g_treeCursor = 0;
        FILE *f = fopen(path, "rb"); int hdr[3];
        if (f) {
            if (fread(hdr, 4, 3, f) == 3 && hdr[0] == g_nav->w && hdr[1] == g_nav->h && hdr[2] == NAV_LAYERS && fread(g_treeDist, 1, (size_t)n, f) == (size_t)n) {
                g_treeCursor = -1; bot_log("trees: loaded %s", path); tree_apply();
            } else memset(g_treeDist, 255, (size_t)n);
            fclose(f);
        }
        return;
    }
    if (g_treeCursor < 0) return;
    int keepM = g_rayMask, keepF = g_rayFlags;
    double t0 = (double)GetTickCount();
    g_rayMask = 0xffff;
    for (int done = 0; g_treeCursor < n; g_treeCursor++) {
        int node = g_treeCursor;
        if (!(g_nav->flags[node] & NAV_WALKABLE) || (g_nav->flags[node] & NAV_WATER) || !g_nav->edges[node]) continue;
        if (++done > 400 || (double)GetTickCount() - t0 > 5) break;
        float p[3], h[3], h2[3], nrm[3], best = 99.0f;
        nav_node_pos(g_nav, node, p);
        for (int d = 0; d < 16; d++) {   // (16: a thin trunk slips between 8 rays)
            float a[3] = {p[0], p[1] + 1.5f, p[2]}, b[3] = {p[0] + sinf(d * 0.392699f) * 2.5f, p[1] + 1.5f, p[2] + cosf(d * 0.392699f) * 2.5f};
            g_rayFlags = 0x35;   // detail mesh + no water / ragdolls / characters
            if (ray_hit(a, b, h, nrm) <= 0 || fabsf(nrm[1]) > 0.6f) continue;
            float dh = sqrtf((h[0] - a[0]) * (h[0] - a[0]) + (h[1] - a[1]) * (h[1] - a[1]) + (h[2] - a[2]) * (h[2] - a[2]));
            if (dh >= best) continue;
            g_rayFlags = 0x34;
            if (ray_hit(a, b, h2, NULL) > 0 && sqrtf((h2[0] - a[0]) * (h2[0] - a[0]) + (h2[1] - a[1]) * (h2[1] - a[1]) + (h2[2] - a[2]) * (h2[2] - a[2])) <= dh + 0.1f) continue;   // a wall: the nav knows it
            best = dh;
        }
        if (best < 2.6f) { g_treeDist[node] = (unsigned char)(best * 10.0f); g_treeCount++; }
    }
    g_rayMask = keepM; g_rayFlags = keepF;
    if (H->frame % 600 == 0) bot_log("trees: %s survey %d%%", g_navName, (int)(100.0 * g_treeCursor / n));
    if (g_treeCursor >= n) {
        if (g_treeCount)   // fill the gaps: a node is at most a neighbour's distance + the step from a trunk
            for (int pass = 0; pass < 2; pass++)
                for (int node = 0; node < n; node++) {
                    if (!(g_nav->flags[node] & NAV_WALKABLE)) continue;
                    for (int d = 0; d < 8; d++) {
                        int nb = nav_step_node(g_nav, node, d);
                        if (nb < 0 || g_treeDist[nb] == 255) continue;
                        int v = g_treeDist[nb] + (int)(((d & 1) ? 1.414f : 1.0f) * g_nav->cell * 10.0f);
                        if (v <= 25 && v < g_treeDist[node]) g_treeDist[node] = (unsigned char)v;
                    }
                }
        int nearCnt = 0;
        for (int i = 0; i < n; i++) if (g_treeDist[i] <= 12) nearCnt++;
        bot_log("trees: survey of %s done - %d node(s) within 2.5 m of a trunk, %d within 1.2 m (soldiers go round)", g_navName, g_treeCount, nearCnt);
        FILE *f = fopen(path, "wb");
        if (f) { int hdr[3] = {g_nav->w, g_nav->h, NAV_LAYERS}; fwrite(hdr, 4, 3, f); fwrite(g_treeDist, 1, (size_t)n, f); fclose(f); }
        g_treeCursor = -1;
        tree_apply();
    }
}
// ---- Taxi road map (BF3 taxi_masks: a jeep keeps to the roads): every drivable node, props beside it dear (class 7 - a gate
// between two posts must not cut an HQ off), street middles cheapest / edges next by the street rule. Built once the
// material + width surveys are done; dropped with the grid. ----
static unsigned char *g_taxiRoad; static unsigned g_taxiFor;
static void taxi_free(void) { if (g_taxiRoad) HeapFree(GetProcessHeap(), 0, g_taxiRoad); g_taxiRoad = NULL; g_taxiFor = 0; }
static const unsigned char *taxi_mask(void)
{
    if (!g_nav || g_navBuilding || !g_driveMask || g_surveyFor != g_nav->serial || g_matCursor >= 0 || g_widthCursor >= 0 || g_treeCursor >= 0 || g_treeFor != g_nav->serial) return NULL;
    if (g_taxiRoad && g_taxiFor == g_nav->serial) return g_taxiRoad;
    if (g_taxiRoad) HeapFree(GetProcessHeap(), 0, g_taxiRoad);
    int nr = 0, n = g_nav->w * g_nav->h * NAV_LAYERS;
    g_taxiRoad = nav_mask_clear_of(g_nav, g_driveMask, 4, 0.0f, &nr); g_taxiFor = g_nav->serial;
    if (!g_taxiRoad) return NULL;
    if (g_nodeObst) for (int k = 0; k < n; k++) if (g_nodeObst[k] && g_taxiRoad[k]) g_taxiRoad[k] = 7;
    nav_mask_streets(g_nav, g_taxiRoad, g_nodeMat);
    bot_log("drive: taxi map for %s - %d node(s), %d street node(s)", g_navName, nr, g_lastStreetNodes);
    return g_taxiRoad;
}
// A vehicle goal on a part of its map its own spot does not join both ways (a courtyard behind a wall at Golmud's E: every pass
// searched all 394k nodes - 470-1170 ms stalls, 2026-11-04): moved to the nearest node of the vehicle's own area within 120 m.
static int *g_mlab[2]; static const unsigned char *g_mlabOf[2]; static unsigned g_mlabFor[2];
static void mask_goal_fix(int slot, const unsigned char *m, const float *from, float *tx, float *tz)
{
    if (!m || !g_nav) return;
    if (g_mlabOf[slot] != m || g_mlabFor[slot] != g_nav->serial) {
        if (g_mlab[slot]) HeapFree(GetProcessHeap(), 0, g_mlab[slot]);
        g_mlab[slot] = nav_twoway_mask_labels(g_nav, m); g_mlabOf[slot] = m; g_mlabFor[slot] = g_nav->serial;
    }
    if (!g_mlab[slot]) return;
    nav_set_path_mask(m);
    int a = nav_node_label(g_nav, g_mlab[slot], from[0], from[1], from[2]), b = nav_node_label(g_nav, g_mlab[slot], *tx, NAN, *tz);
    nav_set_path_mask(NULL);
    float o[3];
    if (a > 0 && a != b && nav_mask_nearest_in(g_nav, m, g_mlab[slot], a, *tx, *tz, 120.0f, o)) { *tx = o[0]; *tz = o[2]; }
}
static int pilot_route(int i, const float *from, float tx, float tz)
{
    char *own = player_vehicle(H->bots[i]);
    if (own && vehicle_kind(own) == VK_LIGHT) {   // BF3 taxi: the roads first (from / to the road nearest), then the vehicle map below
        const unsigned char *m = taxi_mask(); float st[3], tg[3], gx = tx, gz = tz;
        mask_goal_fix(0, m, from, &gx, &gz);
        if (m && nav_mask_nearest(g_nav, m, from[0], from[2], 30.0f, st) && nav_mask_nearest(g_nav, m, gx, gz, 80.0f, tg)) {
            nav_set_path_mask(m); nav_set_vehicle_half(2.5f);
            int n = nav_find_path(g_nav, NULL, from[0], from[1], from[2], tg[0], NAN, tg[2], g_vpath[i], 96);
            if (!n) n = nav_find_path(g_nav, NULL, st[0], st[1], st[2], tg[0], NAN, tg[2], g_vpath[i], 96);   // (from the road beside it)
            nav_set_path_mask(NULL); nav_set_vehicle_half(0);
            if (n) { g_vpathN[i] = n; g_vpathK[i] = 0; g_vpathAt[i] = H->frame; g_vpathFor[i][0] = tx; g_vpathFor[i][1] = tz; return n; }
        }
    }
    if (own && vehicle_kind(own) == VK_BOAT) {   // (BF3 boat routes: the boat mask, straight legs, to the nearest point it can)
        boat_maps();
        if (!g_boatMask) return 0;
        float st[3] = {from[0], from[1], from[2]}, ow[3];   // (start from open water near it: at a pier / the shore its own spot is off the boat map)
        if (nav_open_water_near(g_nav, g_boatMask, from[0], from[2], 80.0f, ow) || nav_mask_nearest(g_nav, g_boatMask, from[0], from[2], 40.0f, ow)) memcpy(st, ow, 12);   // (BF3: open water within 80 m)
        nav_set_path_mask(g_boatMask); nav_set_long_legs(1); nav_set_partial(1);
        int n = nav_find_path(g_nav, NULL, st[0], st[1], st[2], tx, NAN, tz, g_vpath[i], 96);
        nav_set_path_mask(NULL); nav_set_long_legs(0); nav_set_partial(0); nav_set_vehicle_half(0);
        g_vpathN[i] = n; g_vpathK[i] = 0; g_vpathAt[i] = H->frame; g_vpathFor[i][0] = tx; g_vpathFor[i][1] = tz;
        return n;
    }
    double _p0 = perf_now_ms();
    const unsigned char *m = tank_mask();
    if (!m) return 0;
    double _p1 = perf_now_ms();
    nav_set_path_mask(m); nav_set_vehicle_half(2.5f);
    {   // BF3: stopped vehicles are obstacles while a route is planned (6 m round each; not its own)
        static float blk[64 * 4]; int nb = 0; char *own = player_vehicle(H->bots[i]);
        for (int k = 0; k < g_vregN && nb < 64; k++) { float q[3];
            if (g_vreg[k] == own || vehicle_speed(g_vreg[k]) > 0.5f || !vehicle_pos(g_vreg[k], q)) continue;
            if ((q[0] - from[0]) * (q[0] - from[0]) + (q[2] - from[2]) * (q[2] - from[2]) < 8.0f * 8.0f) continue;   // (not right under itself)
            blk[nb * 4] = q[0]; blk[nb * 4 + 1] = q[1]; blk[nb * 4 + 2] = q[2]; blk[nb * 4 + 3] = 6.0f; nb++; }
        for (int k = 0; k < 32 && nb < 64; k++) if (g_strikeUntil[k] > H->frame) { blk[nb * 4] = g_strike[k][0]; blk[nb * 4 + 1] = g_strike[k][1]; blk[nb * 4 + 2] = g_strike[k][2]; blk[nb * 4 + 3] = 5.0f; nb++; }   // struck spots
        nav_set_blockers(blk, nb);
    }
    float gx = tx, gz = tz;
    double _p2 = perf_now_ms();
    nav_set_path_mask(NULL); mask_goal_fix(1, m, from, &gx, &gz); nav_set_path_mask(m);
    double _p3 = perf_now_ms();
    nav_set_max_expanded(100000);   // (a vehicle route that cannot be found must not stall the server)
    int n = nav_find_path(g_nav, NULL, from[0], from[1], from[2], gx, NAN, gz, g_vpath[i], 96);
    double _p4 = perf_now_ms();
    { extern double g_navT[4]; if (_p4 - _p0 > 30) bot_log("slow:   mask %.0f blockers %.0f goalfix %.0f search %.0f ms (last once: snap+buffers %.1f, A* %.1f, after %.1f, pops %.0f heap %.0f) %s", _p1 - _p0, _p2 - _p1, _p3 - _p2, _p4 - _p3, g_navT[1] - g_navT[0], g_navT[2] - g_navT[1], _p4 - g_navT[2], floor(g_navT[3]), (g_navT[3] - floor(g_navT[3])) * 1e7, nav_last_error()); }
    nav_set_blockers(NULL, 0);
    nav_set_path_mask(NULL); nav_set_vehicle_half(0);
    if (!n) {   // (BF3 fallbacks: the infantry route)
        float wy = NAN; gx = tx; gz = tz;
        goal_fix(from, &gx, &wy, &gz);
        n = nav_find_path(g_nav, NULL, from[0], from[1], from[2], gx, wy, gz, g_vpath[i], 96);
    }
    if (!n) {   // (BF3's last fallback: the vehicle map as far as it goes towards the goal - nearer is better than parked)
        nav_set_path_mask(m); nav_set_vehicle_half(2.5f); nav_set_partial(1);
        n = nav_find_path(g_nav, NULL, from[0], from[1], from[2], tx, NAN, tz, g_vpath[i], 96);
        nav_set_partial(0); nav_set_path_mask(NULL); nav_set_vehicle_half(0);
        if (n) { char nm[40]; bot_log("drive: %s has no full route - drives the vehicle map as far as it goes (%d points)", player_name(H->bots[i], nm, sizeof nm), n); }
    }
    nav_set_max_expanded(250000);
    g_vpathN[i] = n; g_vpathK[i] = 0; g_vpathAt[i] = H->frame; g_vpathFor[i][0] = tx; g_vpathFor[i][1] = tz;
    return n;
}
// BF3 vehicle_boxed_in (boats boxed in a dock rammed the one in front): a stopped vehicle within 10 m right in front of its nose
// (3.5 m either side of its line) - a boat is boxed in by that alone; a land vehicle backs out and turns, so only with one behind it
// (8 m) too. Not the one to take.
static char *vehicle_in_front(char *veh, const float *vp, float fx, float fz, float range)
{
    char *best = NULL; float bd = range;
    for (int k = 0; k < g_vregN; k++) {
        char *v = g_vreg[k]; float op[3];
        if (v == veh || !vehicle_pos(v, op)) continue;
        float rx = op[0] - vp[0], rz = op[2] - vp[2], al = rx * fx + rz * fz, lat = fabsf(rx * fz - rz * fx);
        if (al > 1.0f && al < bd && lat < 3.5f && fabsf(op[1] - vp[1]) < 4.0f) { bd = al; best = v; }
    }
    return best;
}
static int vehicle_boxed_in(char *veh)
{
    float m[16], vp[3];
    if (!vehicle_transform(veh, m) || !vehicle_pos(veh, vp)) return 0;
    float hl = sqrtf(m[8] * m[8] + m[10] * m[10]) + 1e-6f;
    char *v = vehicle_in_front(veh, vp, m[8] / hl, m[10] / hl, 10.0f);
    if (!v || vehicle_speed(v) >= 1.0f) return 0;
    if (vehicle_kind(veh) == VK_BOAT) return 1;
    return vehicle_in_front(veh, vp, -m[8] / hl, -m[10] / hl, 8.0f) != NULL;
}
static char *g_pilotClaim[MAX_BOTS]; static unsigned g_pilotClaimAt[MAX_BOTS];   // the vehicle a Pilot is going for (others leave it, 20 s)
static char *pilot_pick_ride(int i)
{
    char *so = player_soldier(H->bots[i]); float me[3], vp[3];
    if (!so || !safe_read(so + OFF_SOLDIER_POS, me, 12)) return NULL;
    int team = player_team(H->bots[i]); char *best = NULL; float bd = 1e30f;
    {   // the squad's flag over the water: a boat first (BF3 boat need rule) - own side or neutral, within 150 m
        int defend = 0, f = squad_objective(team, player_squad(H->bots[i]), &defend); float fp[3];
        if (f >= 0 && flag_pos(f, fp) && need_boat(me, fp))
            for (int k = 0; k < g_vregN; k++) {
                char *v = g_vreg[k]; int vt = vehicle_team(v);
                if (vehicle_kind(v) != VK_BOAT || (vt && vt != team) || vehicle_occupied(v) || vehicle_bad(v) || vehicle_boxed_in(v) || !vehicle_pos(v, vp)) continue;
                float dd = (vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2]);
                if (dd < 150.0f * 150.0f && dd < bd) { bd = dd; best = v; }
            }
        if (best) return best;
    }
    {   // BF3's vehicle rotation (the user, 2026-10-18; again 2026-11-05): per team, Pilots take transport helicopter, armour, air attack (attack
        // helicopter - jets once they fly), armour - again and again; a claim moves the team's turn on; the turn's kind with none free: the next
        // kind that has one; within a kind the one used longest ago (never: first), a tie the nearest; one another Pilot has claimed: not again
        // (three Pilots took the same KA-60, 2026-11-05). None of those: mobile AA, then a light vehicle.
        static int seq[3]; static const int seqG[4] = {0, 1, 2, 1}; static const char *gn[3] = {"transport helicopter", "armour", "air attack"};
        char *rotV[3] = {0, 0, 0}; float rotD[3] = {1e30f, 1e30f, 1e30f}; unsigned rotU[3] = {0, 0, 0}; char *aa = NULL, *light = NULL; float aaD = 1e30f, lightD = 1e30f;
        for (int k = 0; k < g_vregN; k++) {
            char *v = g_vreg[k]; int kind = vehicle_kind(v);
            if (vehicle_team(v) != team || vehicle_occupied(v) || vehicle_bad(v) || vehicle_boxed_in(v) || !vehicle_pos(v, vp)) continue;
            int claimed = 0; for (int j = 0; j < H->botCount && !claimed; j++) if (j != i && g_pilotClaim[j] == v && H->frame - g_pilotClaimAt[j] < 20 * 60) claimed = 1;
            if (claimed) continue;
            float dd = (vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2]);
            int g = kind == VK_TRANSPORT_HELI ? 0 : (kind == VK_TANK || kind == VK_IFV) ? 1 : kind == VK_ATTACK_HELI ? 2 : -1;
            if (g < 0) { if (kind == VK_AA && dd < aaD) { aaD = dd; aa = v; } else if (kind == VK_LIGHT && dd < lightD) { lightD = dd; light = v; } continue; }
            unsigned u = vehicle_used_at(v);
            if (!rotV[g] || u < rotU[g] || (u == rotU[g] && dd < rotD[g])) { rotV[g] = v; rotU[g] = u; rotD[g] = dd; }
        }
        int t = team == 1 || team == 2 ? team : 1;
        for (int st = 0; st < 4 && !best; st++) {
            int slot = (seq[t] + st) % 4, g = seqG[slot];
            if (!rotV[g]) continue;
            best = rotV[g]; seq[t] = (slot + 1) % 4;
            char nm[40], vn[48]; bot_log("pilot: %s - rotation turn %d (%s)%s: the %s; next: %s", player_name(H->bots[i], nm, sizeof nm), slot + 1, gn[g],
                                         st ? " - its turn's kind had none free" : "", vehicle_name(best, vn, sizeof vn), gn[seqG[seq[t]]]);
        }
        if (!best) best = aa ? aa : light;
        if (best) { g_pilotClaim[i] = best; g_pilotClaimAt[i] = H->frame; }
    }
    return best;
}
static int squad_objective(int team, int squad, int *defend);
static int player_squad(char *pl);
// One driver step (BF3 tank / taxi driving): pure pursuit over the tank mask to (tx, tz); stops within `arrive`. 1 = there.
static int drive_vehicle(int i, char *veh, float tx, float tz, float arrive, int flagNo)
{
    BotDrive *d = DRIVE(i); char *pl = H->bots[i]; char nm[40], vn[48];
    float vp[3];
    if (!vehicle_pos(veh, vp)) return 0;
    d->on = 1; d->manual = 1; d->mode = 0; d->aimOn = 0; d->strafe = 0;
    float dist = sqrtf((tx - vp[0]) * (tx - vp[0]) + (tz - vp[2]) * (tz - vp[2]));
    if (dist < arrive) { d->fwd = 0; d->turn = 0; g_vpathN[i] = 0; return 1; }
    if (((!g_vpathN[i] && H->frame - g_vpathAt[i] > 3 * 60) || (g_vpathN[i] && H->frame - g_vpathAt[i] > 10 * 60) || fabsf(g_vpathFor[i][0] - tx) > 1 || fabsf(g_vpathFor[i][1] - tz) > 1) && plan_budget_left()) {
        double _t0 = perf_now_ms();
        int n = pilot_route(i, vp, tx, tz);
        plan_spent(perf_now_ms() - _t0);
        if (perf_now_ms() - _t0 > 30) bot_log("slow: vehicle route %.0f ms (%s, %d pts, %s)", perf_now_ms() - _t0, vehicle_name(veh, vn, sizeof vn), n, nav_last_error());
        if (!n) { g_vpathN[i] = 0; g_vpathAt[i] = H->frame; g_vpathFor[i][0] = tx; g_vpathFor[i][1] = tz; }   // (no map yet after a reload: it retried and logged every frame)
        bot_log("drive: %s drives its %s to %s%d (%.0f m, %d waypoint(s))%s%s", player_name(pl, nm, sizeof nm), vehicle_name(veh, vn, sizeof vn), flagNo >= 0 ? "flag #" : "point ", flagNo, dist, n,
                n ? "" : " - ", n ? "" : nav_last_error());
    }
    if (H->frame < g_vreverseUntil[i]) { d->fwd = -1.0f; d->turn = (g_vstuckN[i] & 1) ? 0.8f : -0.8f; return 0; }   // reverse, wheel turned (alternating)
    float wx = tx, wz = tz;
    while (g_vpathK[i] < g_vpathN[i] - 1) {
        float *w = g_vpath[i] + g_vpathK[i] * 3;
        if ((w[0] - vp[0]) * (w[0] - vp[0]) + (w[2] - vp[2]) * (w[2] - vp[2]) > PP_LOOK * PP_LOOK) break;
        g_vpathK[i]++;
    }
    if (g_vpathN[i]) { float *w = g_vpath[i] + g_vpathK[i] * 3; wx = w[0]; wz = w[2]; }
    float want = atan2f(wx - vp[0], wz - vp[2]), head = vehicle_heading(veh), err = want - head;
    while (err > 3.14159265f) err -= 6.2831853f;
    while (err < -3.14159265f) err += 6.2831853f;
    float t = -err * 1.5f;
    d->turn = t > 1 ? 1 : t < -1 ? -1 : t;
    d->fwd = fabsf(err) > 1.05f ? 0.0f : fabsf(err) > 0.5f ? 0.5f : 1.0f;
    {   // spacing: another vehicle within 12 m ahead -> slow down (stop under 6 m)
        float fx = sinf(head), fz = cosf(head);
        for (int k = 0; k < g_vregN; k++) { float q[3];
            if (g_vreg[k] == veh || !vehicle_pos(g_vreg[k], q)) continue;
            float ax = q[0] - vp[0], az = q[2] - vp[2], along = ax * fx + az * fz, side = fabsf(ax * fz - az * fx);
            if (along > 0 && along < 12.0f && side < 3.5f) { if (along < 6.0f) d->fwd = 0; else if (d->fwd > 0.4f) d->fwd = 0.4f; } }
    }
    if (vehicle_kind(veh) == VK_BOAT && (H->frame + i) % 15 == 0 && g_boatMask && g_vpathN[i] > 0) {   // BF3 land-ahead check (Wake's spawn island
        static unsigned landSeenAt[MAX_BOTS];                                                      //  beached two RHIBs): land under the bow
        float *last = g_vpath[i] + (g_vpathN[i] - 1) * 3, spd = vehicle_speed(veh);
        if ((last[0] - vp[0]) * (last[0] - vp[0]) + (last[2] - vp[2]) * (last[2] - vp[2]) > 45.0f * 45.0f && spd > 2.0f && H->frame - landSeenAt[i] > 5 * 60) {
            float fx = sinf(head), fz = cosf(head), ahead = 12.0f + spd * 0.6f; int keepF = g_rayFlags, keepM = g_rayMask;
            g_rayFlags = 0x10; g_rayMask = 0xffff;   // (stops at the water surface: water hits are the sea)
            for (int r = -1; r <= 1; r++) {
                float px = vp[0] + fx * ahead + fz * r * 4.0f, pz = vp[2] + fz * ahead - fx * r * 4.0f, a2[3] = {px, vp[1] + 6.0f, pz}, b2[3] = {px, vp[1] - 8.0f, pz}, h2[3], n2[3];
                if (ray_hit(a2, b2, h2, n2) > 0 && !(g_lastHit.body && rd64(g_lastHit.body) == (uint64_t)EXE(VT_WATER_BODY)) && h2[1] > vp[1] - 1.5f) {
                    int k = nav_mask_block(g_nav, g_boatMask, px, pz, 8.0f);
                    bot_log("drive: %s's boat sees land %.0f m ahead at (%.0f, %.0f) - %d node(s) off the water map, re-routes", player_name(pl, nm, sizeof nm), ahead, px, pz, k);
                    landSeenAt[i] = H->frame; g_vpathN[i] = 0; g_vpathAt[i] = 0; g_vreverseUntil[i] = H->frame + 45;
                    break;
                }
            }
            g_rayFlags = keepF; g_rayMask = keepM;
        }
    }
    {   // BF3: no 5 m of progress in 30 s while driving -> the vehicle is bad for 2 min, the driver gets out
        if ((vp[0] - g_progPos[i][0]) * (vp[0] - g_progPos[i][0]) + (vp[2] - g_progPos[i][2]) * (vp[2] - g_progPos[i][2]) > 25.0f || !g_progAt[i]) { memcpy(g_progPos[i], vp, 12); g_progAt[i] = H->frame; }
        else if (H->frame - g_progAt[i] > 30 * 60) {
            int k = g_badN++ % 16; g_badVeh[k] = veh; g_badUntil[k] = H->frame + 120 * 60; g_progAt[i] = 0;
            bot_log("drive: %s made no progress in its %s for 30 s - gets out, the vehicle is avoided for 2 min", player_name(pl, nm, sizeof nm), vehicle_name(veh, vn, sizeof vn));
            for (int b = 0; b < H->botCount; b++) if (player_vehicle(H->bots[b]) == veh) bot_exit_vehicle(b);
            d->fwd = d->turn = 0; return 0;
        }
    }
    float mv = sqrtf((vp[0] - g_vlastPos[i][0]) * (vp[0] - g_vlastPos[i][0]) + (vp[2] - g_vlastPos[i][2]) * (vp[2] - g_vlastPos[i][2]));
    if (mv > 1.0f || d->fwd == 0) { g_vstuckAt[i] = H->frame; memcpy(g_vlastPos[i], vp, 12); }
    else if (H->frame - g_vstuckAt[i] > 4 * 60) {
        g_vreverseUntil[i] = H->frame + 2 * 60; g_vstuckAt[i] = H->frame + 2 * 60; g_vpathN[i] = 0; g_vstuckN[i]++;
        {   // BF3 stuck-spot striking: the spot ahead of it is an obstacle for vehicle routes for 2 min
            float hx = sinf(head), hz = cosf(head); int k = g_strikeN++ % 32;
            g_strike[k][0] = vp[0] + hx * 4; g_strike[k][1] = vp[1]; g_strike[k][2] = vp[2] + hz * 4; g_strikeUntil[k] = H->frame + 120 * 60;
        }
        bot_log("drive: %s is stuck - reversing (spot struck off for 2 min)", player_name(pl, nm, sizeof nm));
    }
    return 0;
}
static int can_see(const float *eye, const float *tgt, float dist);
static int g_pilotTest = -1;
static char *g_bailed[MAX_BOTS]; static unsigned g_repairCallAt[MAX_BOTS];
static void repair_call(int i, char *veh);
static char *g_rideFor[MAX_BOTS]; static float g_ridePos[MAX_BOTS][3]; static unsigned g_rideUntil[MAX_BOTS], g_rideWaitAt[MAX_BOTS];
#define RIDE_RANGE 600.0f
static int vehicle_free_seats(char *veh, char *asker);
static void ride_request(char *caller)
{
    char *cs = player_soldier(caller), nm[40], cn[40], vn[48]; float cp[3];
    if (!cs || player_vehicle(caller) || !safe_read(cs + OFF_SOLDIER_POS, cp, 12)) return;
    int team = player_team(caller), best = -1; float bd = RIDE_RANGE;
    int wet = g_nav && !g_navBuilding && nav_is_water(g_nav, cp[0], cp[1], cp[2]);   // BF3: a swimmer - boats only (a helicopter flew into the sea for one)
    for (int i = 0; i < H->botCount; i++) {
        char *v = player_vehicle(H->bots[i]); float vp[3]; int kind;
        if (!v || !is_pilot_bot(i) || player_team(H->bots[i]) != team || rd32(H->bots[i] + 0x14e0) != 0 || g_rideFor[i]) continue;
        kind = vehicle_kind(v);
        if ((wet ? kind != VK_BOAT : (kind != VK_LIGHT && kind != VK_IFV)) || !vehicle_pos(v, vp) || vehicle_free_seats(v, caller) < 2) continue;
        float dd = sqrtf((vp[0] - cp[0]) * (vp[0] - cp[0]) + (vp[2] - cp[2]) * (vp[2] - cp[2]));
        if (dd < bd) { bd = dd; best = i; }
    }
    player_name(caller, cn, sizeof cn);
    if (best < 0) { bot_log("ride: %s needs a ride - no Pilot with seats within %.0f m", cn, RIDE_RANGE); return; }
    g_rideFor[best] = caller; memcpy(g_ridePos[best], cp, 12); g_rideUntil[best] = H->frame + 120 * 60; g_rideWaitAt[best] = 0;
    bot_log("ride: %s is on its way to %s in a %s (%.0f m)", player_name(H->bots[best], nm, sizeof nm), cn, vehicle_name(player_vehicle(H->bots[best]), vn, sizeof vn), bd);
}
static int g_owFlag[MAX_BOTS], g_owHave[MAX_BOTS]; static float g_owPos[MAX_BOTS][3];   // tank overwatch spot   // "pilottest <bot#|-1>": pilot_tick leaves that bot alone (input research)
// ---- A Pilot's jeep is a taxi with a job (BF3, the user 2026-10-13): drive to the nearest group of friendly bots on foot (500 m;
// a bot with another within 20 m), stop beside it and call "Get in!" (10 s at most; a group that does not board is skipped for
// 30 s), drive them to the nearest uncaptured flag and get out WITH them ~60 m from it (the Pilot is infantry again until a ride).
// Nobody to pick up: to that flag alone, out there. ----
static unsigned char g_taxiPh[MAX_BOTS]; static unsigned g_taxiUntil[MAX_BOTS]; static char *g_taxiGrp[MAX_BOTS];
static char *g_taxiSkip[MAX_BOTS][4]; static unsigned g_taxiSkipAt[MAX_BOTS][4];
static void order_get_in(char *sender);
static int flag_ours(int f, int team);
static void taxi_job(int i, char *veh, const float *vp)
{
    char *pl = H->bots[i], nm[40], gn[40]; int team = player_team(pl), riders = 0;
    static char *taxiVeh[MAX_BOTS];
    if (taxiVeh[i] != veh) { taxiVeh[i] = veh; g_taxiPh[i] = 0; g_taxiGrp[i] = NULL; }   // (another ride: a new job)
    if (g_taxiPh[i] == 3) { DRIVE(i)->fwd = DRIVE(i)->turn = 0; if (H->frame < g_taxiUntil[i]) return; g_taxiPh[i] = 0; }   // dropped off: getting out (5 s, then a new job)
    for (int b = 0; b < H->botCount; b++) if (b != i && player_vehicle(H->bots[b]) == veh) riders++;
    int f = -1; float bf = 1e30f, fp[3];   // the nearest uncaptured flag
    for (int k = 0; k < g_flagN; k++) { float q[3]; if (!flag_pos(k, q) || flag_ours(k, team)) continue;
        float dd = (q[0] - vp[0]) * (q[0] - vp[0]) + (q[2] - vp[2]) * (q[2] - vp[2]); if (dd < bf) { bf = dd; f = k; } }
    if (g_taxiPh[i] == 0 && riders) g_taxiPh[i] = 2;
    if (g_taxiPh[i] == 0) {   // find a group (twice a second - every bot against every bot: 3 ms a tick when done every frame)
        static char *lastBest[MAX_BOTS]; static float lastGp[MAX_BOTS][3]; static float lastBd[MAX_BOTS];
        char *best = NULL; float bd = 500.0f, gp[3] = {0, 0, 0};
        int search = (H->frame + i) % 30 == 0 || !lastBest[i] || !player_soldier(lastBest[i]) || player_vehicle(lastBest[i]);
        if (!search) { best = lastBest[i]; bd = lastBd[i]; char *bs = player_soldier(best); if (!bs || !safe_read(bs + OFF_SOLDIER_POS, gp, 12)) memcpy(gp, lastGp[i], 12); }
        for (int b = 0; b < H->botCount && search; b++) {
            char *bp = H->bots[b], *bs = player_soldier(bp); float p[3];
            if (b == i || !bs || player_team(bp) != team || player_vehicle(bp) || is_pilot_bot(b) || g_boardUntil[b] || !safe_read(bs + OFF_SOLDIER_POS, p, 12)) continue;
            int skip = 0; for (int k = 0; k < 4; k++) if (g_taxiSkip[i][k] == bp && H->frame - g_taxiSkipAt[i][k] < 30 * 60) skip = 1;
            if (skip) continue;
            float dd = sqrtf((p[0] - vp[0]) * (p[0] - vp[0]) + (p[2] - vp[2]) * (p[2] - vp[2]));
            if (bp == g_taxiGrp[i]) dd *= 0.5f;   // (the group it is driving to stays its pick unless another is under half as far)
            if (dd >= bd) continue;
            int mates = 0;
            for (int o = 0; o < H->botCount && !mates; o++) { char *os = player_soldier(H->bots[o]); float q[3];
                if (o != b && o != i && os && player_team(H->bots[o]) == team && !player_vehicle(H->bots[o]) && safe_read(os + OFF_SOLDIER_POS, q, 12) && (q[0] - p[0]) * (q[0] - p[0]) + (q[2] - p[2]) * (q[2] - p[2]) < 20.0f * 20.0f) mates = 1; }
            if (!mates) continue;
            bd = dd; best = bp; memcpy(gp, p, 12);
        }
        if (search) { lastBest[i] = best; lastBd[i] = bd; memcpy(lastGp[i], gp, 12); }
        if (!best) { if (f < 0) { DRIVE(i)->fwd = DRIVE(i)->turn = 0; return; } g_taxiPh[i] = 2; bot_log("taxi: %s has nobody to pick up - drives to flag #%d alone", player_name(pl, nm, sizeof nm), f); return; }
        static float aimAt[MAX_BOTS][3];
        if (g_taxiGrp[i] != best) { g_taxiGrp[i] = best; memcpy(aimAt[i], gp, 12); bot_log("taxi: %s drives to pick up %s's group (%.0f m)", player_name(pl, nm, sizeof nm), player_name(best, gn, sizeof gn), bd); }
        if ((aimAt[i][0] - gp[0]) * (aimAt[i][0] - gp[0]) + (aimAt[i][2] - gp[2]) * (aimAt[i][2] - gp[2]) > 15.0f * 15.0f) memcpy(aimAt[i], gp, 12);   // (re-aimed only when the group moved 15 m)
        if ((gp[0] - vp[0]) * (gp[0] - vp[0]) + (gp[2] - vp[2]) * (gp[2] - vp[2]) < 12.0f * 12.0f || drive_vehicle(i, veh, aimAt[i][0], aimAt[i][2], 10.0f, -1)) {
            g_taxiPh[i] = 1; g_taxiUntil[i] = H->frame + 10 * 60;
            bot_log("taxi: %s - Get in! (%s's group)", player_name(pl, nm, sizeof nm), player_name(best, gn, sizeof gn));
            order_get_in(pl);
        }
        return;
    }
    if (g_taxiPh[i] == 1) {   // loading
        BotDrive *d = DRIVE(i); d->fwd = d->turn = 0;
        int coming = 0; for (int b = 0; b < H->botCount; b++) if (g_boardUntil[b] && g_boardVeh[b] == veh) coming++;
        if (coming && H->frame < g_taxiUntil[i]) return;
        if (!riders) {   // nobody boarded: skip that group 30 s
            int k = 0; for (int q = 1; q < 4; q++) if (g_taxiSkipAt[i][q] < g_taxiSkipAt[i][k]) k = q;
            g_taxiSkip[i][k] = g_taxiGrp[i]; g_taxiSkipAt[i][k] = H->frame;
            bot_log("taxi: %s - nobody got in, another group", player_name(pl, nm, sizeof nm));
            g_taxiPh[i] = 0; g_taxiGrp[i] = NULL; return;
        }
        g_taxiPh[i] = 2;
        bot_log("taxi: %s leaves with %d rider(s) for flag #%d", player_name(pl, nm, sizeof nm), riders, f);
        return;
    }
    if (f < 0 || !flag_pos(f, fp)) { DRIVE(i)->fwd = DRIVE(i)->turn = 0; return; }   // (every flag ours)
    if (drive_vehicle(i, veh, fp[0], fp[2], 60.0f, f)) {   // delivered: everyone out, the Pilot too
        bot_log("taxi: %s drops %d rider(s) at flag #%d - everyone out", player_name(pl, nm, sizeof nm), riders, f);
        for (int b = 0; b < H->botCount; b++) if (player_vehicle(H->bots[b]) == veh) bot_exit_vehicle(b);
        g_taxiPh[i] = 3; g_taxiGrp[i] = NULL; g_taxiUntil[i] = H->frame + 5 * 60;
    }
}
// ---- Tank gunnery (BF3 tank_gun / turret tracking; 2026-11-05 with the user on Whiteout): the driver's seat aims the turret. The gun is
// read back from its ServerWeapon: world matrix +0x40 (forward +0x60, position +0x70) - VERIFIED, it follows the turret (yaw) and barrel
// (pitch). A tank's gun: of the weapons within 5 m of it, the biggest group pointing the same way (7 turret weapons vs 2 hull / 2 coax).
// Target (BF3 priority): an enemy tank / IFV within 300 m, a light vehicle / boat 250 m, else infantry 150 m - in sight from the gun.
// Aim: lead (target velocity x flight time at ~250 m/s) and drop (0.5 g t^2); yaw / pitch axes proportional to the error, each axis'
// sign learned on its first use (a nudge, which way the gun moved); fire within 1.5 deg, once per 4.5 s.
static char *g_tgGun[MAX_BOTS], *g_tgFor[MAX_BOTS]; static unsigned g_tgFindAt[MAX_BOTS], g_tgShotAt[MAX_BOTS];
static float g_tgSign[2] = {0, 0}; static float g_tgCal[MAX_BOTS][3]; static unsigned g_tgCalAt[MAX_BOTS]; static int g_tgCalAxis[MAX_BOTS];
static char *g_tgTarget[MAX_BOTS]; static float g_tgLast[MAX_BOTS][3]; static unsigned g_tgLastAt[MAX_BOTS];
static unsigned char g_tgCoax[MAX_BOTS]; static unsigned g_tgSwitchAt[MAX_BOTS];   // the coax selected (BF3: infantry get the machine gun), when it last switched
static int vweapon_dir(char *w, float *fwd, float *pos)
{
    float m[16];
    if (!w || rd64(w) != (uint64_t)EXE(VT_SERVER_WEAPON) || !safe_read(w + 0x40, m, 64)) return 0;
    fwd[0] = m[8]; fwd[1] = m[9]; fwd[2] = m[10]; pos[0] = m[12]; pos[1] = m[13]; pos[2] = m[14];
    return isfinite(fwd[0]) && fabsf(fwd[0]) <= 1.01f && fabsf(fwd[2]) <= 1.01f && sane_pos(pos);
}
static char *tank_gun_find(char *veh)
{
    static char *vw[MAX_VWEAPONS]; static int nvw;
    LONG n = InterlockedExchange(&g_vwScanN, -1);
    if (n >= 0) { nvw = n; for (int k = 0; k < n; k++) vw[k] = g_vwScan[k]; }
    float vp[3]; if (!vehicle_pos(veh, vp)) return NULL;
    char *cand[32]; float f[32][3]; int nn = 0;
    for (int k = 0; k < nvw && nn < 32; k++) { float d[3], p[3];
        if (!vweapon_dir(vw[k], d, p) || (p[0] - vp[0]) * (p[0] - vp[0]) + (p[2] - vp[2]) * (p[2] - vp[2]) > 5.0f * 5.0f || fabsf(p[1] - vp[1]) > 5.0f) continue;
        cand[nn] = vw[k]; memcpy(f[nn], d, 12); nn++; }
    int best = -1, bestN = 0;
    for (int a = 0; a < nn; a++) { int m = 0; for (int b = 0; b < nn; b++) if (f[a][0] * f[b][0] + f[a][1] * f[b][1] + f[a][2] * f[b][2] > 0.9995f) m++; if (m > bestN) { bestN = m; best = a; } }
    return best >= 0 ? cand[best] : NULL;
}
// In sight from a gun: a clear ray from 1.5 m out of the muzzle (not our own hull); for a vehicle, a hit within 4.5 m of its middle is the
// vehicle itself (BF3 - the ray stops on its hull: a friendly tank bumper to bumper with a T-90 "saw no target", 2026-11-05)
static int gun_sees(const float *gp, const float *p, float d, int vehicle, const float *own)   // own: our vehicle's middle (its hull is skipped)
{
    if (d < 0.5f) return 1;
    float ux = (p[0] - gp[0]) / d, uy = (p[1] - gp[1]) / d, uz = (p[2] - gp[2]) / d, from[3] = {gp[0] + ux * 1.5f, gp[1] + uy * 1.5f, gp[2] + uz * 1.5f}, hit[3];
    for (int tries = 0; tries < 4; tries++) {
        if (!ray_hit(from, p, hit, NULL)) return 1;
        if (vehicle && (hit[0] - p[0]) * (hit[0] - p[0]) + (hit[1] - p[1]) * (hit[1] - p[1]) + (hit[2] - p[2]) * (hit[2] - p[2]) < 4.5f * 4.5f) return 1;   // (its own hull)
        if (!own || (hit[0] - own[0]) * (hit[0] - own[0]) + (hit[2] - own[2]) * (hit[2] - own[2]) > 7.0f * 7.0f) return 0;   // (something in between)
        from[0] = hit[0] + ux * 0.4f; from[1] = hit[1] + uy * 0.4f; from[2] = hit[2] + uz * 0.4f;   // (our own hull / barrel: on past it)
    }
    return 0;
}
static char *tank_target(int i, const float *gp, float *tp)
{
    char *pl = H->bots[i], *pls[128], *best = NULL; int team = player_team(pl), n = all_players(pls, 128); float bs = 1e30f;
    float own[3]; int ownOk = player_vehicle(pl) && vehicle_pos(player_vehicle(pl), own);
    for (int k = 0; k < n; k++) {
        if (player_team(pls[k]) != 3 - team) continue;
        char *es = player_soldier(pls[k]), *ev = player_vehicle(pls[k]); float p[3];
        if (!es) continue;
        if (ev) { if (!vehicle_pos(ev, p)) continue; p[1] += 1.5f; } else { if (!safe_read(es + OFF_SOLDIER_POS, p, 12)) continue; p[1] += 1.2f; }
        int kd = ev ? vehicle_kind(ev) : -1;
        float range = !ev ? 150.0f : (kd == VK_TANK || kd == VK_IFV || kd == VK_AA) ? 300.0f : 250.0f, pri = !ev ? 3.0f : (kd == VK_TANK || kd == VK_IFV || kd == VK_AA) ? 1.0f : 2.0f;
        float dx = p[0] - gp[0], dy = p[1] - gp[1], dz = p[2] - gp[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > range || d < (ev ? 3.0f : 6.0f)) continue;
        float score = pri * 1000.0f + d - (pls[k] == g_tgTarget[i] ? 500.0f : 0.0f);   // (BF3: the gun keeps its target while it is in sight - it hopped every second)
        if (score >= bs || !gun_sees(gp, p, d, ev != NULL, ownOk ? own : NULL)) continue;
        bs = score; best = pls[k]; memcpy(tp, p, 12);
    }
    return best;
}
static void tank_gun(int i, char *veh)
{
    char nm[40], tn[40];
    if (g_tgFor[i] != veh) g_tgCoax[i] = 0;   // (a vehicle is entered on its main gun)
    if (g_tgFor[i] != veh || (H->frame >= g_tgFindAt[i] && !g_tgGun[i])) { g_tgFor[i] = veh; g_tgGun[i] = tank_gun_find(veh); g_tgFindAt[i] = H->frame + 120; g_tgCalAt[i] = 0; }
    float gf[3], gp[3];
    static unsigned said[MAX_BOTS]; int say = H->frame - said[i] > 600; if (say) said[i] = H->frame;
    if (!vweapon_dir(g_tgGun[i], gf, gp)) { if (say) bot_log("tank: %s - its gun not found yet", player_name(H->bots[i], nm, sizeof nm)); g_tgGun[i] = NULL; g_turOn[i] = 0; return; }
    float tp[3]; char *t = tank_target(i, (float[3]){gp[0], gp[1] + 0.6f, gp[2]}, tp);
    if (!t) { if (say) bot_log("tank: %s - gun %p at yaw %.0f, no target in sight", player_name(H->bots[i], nm, sizeof nm), g_tgGun[i], atan2f(gf[0], gf[2]) * 57.3f); g_turOn[i] = 0; g_tgTarget[i] = NULL; return; }
    if (t != g_tgTarget[i]) { g_tgTarget[i] = t; g_tgLastAt[i] = 0; bot_log("tank: %s's gun takes on %s", player_name(H->bots[i], nm, sizeof nm), player_name(t, tn, sizeof tn)); }
    float v[3] = {0, 0, 0};   // the target's velocity (lead)
    if (g_tgLastAt[i] && H->frame > g_tgLastAt[i]) { float dt = (H->frame - g_tgLastAt[i]) / 60.0f; for (int k = 0; k < 3; k++) v[k] = (tp[k] - g_tgLast[i][k]) / dt; float sp = sqrtf(v[0] * v[0] + v[2] * v[2]); if (sp > 40.0f) v[0] = v[1] = v[2] = 0; }
    if (!g_tgLastAt[i] || H->frame - g_tgLastAt[i] >= 15) { memcpy(g_tgLast[i], tp, 12); g_tgLastAt[i] = H->frame; }
    int infantry = !player_vehicle(t);
    if (infantry != g_tgCoax[i] && H->frame - g_tgSwitchAt[i] > 60 && i < 64) {   // the coax for infantry, the main gun for vehicles (switch weapon 33ebbc10)
        g_pressHash[i] = 0x33ebbc10u; g_pressUntil[i] = H->frame + 6; g_tgCoax[i] = (unsigned char)infantry; g_tgSwitchAt[i] = H->frame;
        bot_log("tank: %s switches to its %s", player_name(H->bots[i], nm, sizeof nm), infantry ? "coax" : "main gun");
    }
    float dx = tp[0] - gp[0], dz = tp[2] - gp[2], hd = sqrtf(dx * dx + dz * dz), tf = hd / (g_tgCoax[i] ? 600.0f : 250.0f);
    float ax = tp[0] + v[0] * tf, az = tp[2] + v[2] * tf, ay = tp[1] + v[1] * tf + 0.5f * 9.81f * tf * tf;
    float wantYaw = atan2f(ax - gp[0], az - gp[2]), wantPitch = atan2f(ay - gp[1], hd);
    float yaw = atan2f(gf[0], gf[2]), pitch = asinf(gf[1] > 1 ? 1 : gf[1] < -1 ? -1 : gf[1]);
    float ey = wantYaw - yaw; while (ey > 3.14159265f) ey -= 6.2831853f; while (ey < -3.14159265f) ey += 6.2831853f;
    float ep = wantPitch - pitch;
    g_turOn[i] = 1;
    if (!g_tgSign[0] || !g_tgSign[1]) {   // calibrate: nudge an axis +0.3 for 0.25 s and see which way the gun went
        int ax2 = !g_tgSign[0] ? 0 : 1;
        if (!g_tgCalAt[i] || g_tgCalAxis[i] != ax2) { g_tgCalAt[i] = H->frame ? H->frame : 1; g_tgCalAxis[i] = ax2; g_tgCal[i][0] = yaw; g_tgCal[i][1] = pitch; }
        g_turYaw[i] = ax2 == 0 ? 0.3f : 0; g_turPitch[i] = ax2 == 1 ? 0.3f : 0;
        if (H->frame - g_tgCalAt[i] >= 15) {
            float dYaw = yaw - g_tgCal[i][0]; while (dYaw > 3.14159265f) dYaw -= 6.2831853f; while (dYaw < -3.14159265f) dYaw += 6.2831853f;
            float dd = ax2 == 0 ? dYaw : pitch - g_tgCal[i][1];
            if (fabsf(dd) > 0.005f) { g_tgSign[ax2] = dd > 0 ? 1.0f : -1.0f; bot_log("tank: turret %s axis calibrated - +input turns it %s", ax2 ? "pitch" : "yaw", dd > 0 ? "up / right-handed +" : "the other way"); }
            g_tgCalAt[i] = 0;
        }
        return;
    }
    float uy = g_tgSign[0] * ey * 1.5f, up = g_tgSign[1] * ep * 2.0f;
    g_turYaw[i] = uy > 0.6f ? 0.6f : uy < -0.6f ? -0.6f : uy; g_turPitch[i] = up > 0.5f ? 0.5f : up < -0.5f ? -0.5f : up;
    if (H->frame - g_tgSwitchAt[i] < 30) return;   // (the switch: half a second before firing)
    if (g_tgCoax[i]) {   // coax: bursts of 1/3 s every 2/3 s within 3 deg
        if (fabsf(ey) < 0.052f && fabsf(ep) < 0.052f && H->frame - g_tgShotAt[i] > 40) {
            g_tgShotAt[i] = H->frame; g_turFire[i] = 20;
            static unsigned said2[MAX_BOTS]; if (H->frame - said2[i] > 300) { said2[i] = H->frame; bot_log("tank: %s's coax fires at %s (%.0f m)", player_name(H->bots[i], nm, sizeof nm), player_name(t, tn, sizeof tn), hd); }
        }
    }
    else if (fabsf(ey) < 0.026f && fabsf(ep) < 0.026f && H->frame - g_tgShotAt[i] > 270) {   // main gun: 1.5 deg, a shell every 4.5 s
        g_tgShotAt[i] = H->frame; g_turFire[i] = 6;
        bot_log("tank: %s fires at %s (%.0f m, lead %.1f m)", player_name(H->bots[i], nm, sizeof nm), player_name(t, tn, sizeof tn), hd, sqrtf(v[0] * v[0] + v[2] * v[2]) * tf);
    }
}
// ---- Gunner seats (BF3 seat weapon aim, tracker 166; 2026-11-05): a bot in a passenger seat (player +0x14e0 != 0) works that seat's gun with
// the same inputs as the tank's turret (yaw 3cb631f5 / pitch d30e818e / fire 3caf8530 + 5dcb783a). Which ServerWeapon is the seat's: it
// nudges the yaw axis for 1/3 s and takes the weapon near the vehicle that turned (that also gives the axis' sign); then the pitch axis
// the same way. Targets (BF3: vehicles first, then infantry): a light vehicle / boat / helicopter within 250 m, else infantry within 150 m;
// bursts of 1/3 s within 3 deg (bullet ~600 m/s, its drop). A seat with no gun (a passenger seat): nothing to do, tried again in 15 s.
static char *g_gnGun[MAX_BOTS], *g_gnVeh[MAX_BOTS]; static unsigned g_gnStep[MAX_BOTS], g_gnAt[MAX_BOTS], g_gnRetryAt[MAX_BOTS], g_gnShotAt[MAX_BOTS];
static float g_gnSign[MAX_BOTS][2]; static char *g_gnCand[MAX_BOTS][24]; static float g_gnCandYaw[MAX_BOTS][24][2]; static int g_gnCandN[MAX_BOTS];
static char *g_gnTarget[MAX_BOTS];
static char *gunner_target(int i, const float *gp, float *tp)
{
    char *pl = H->bots[i], *pls[128], *best = NULL; int team = player_team(pl), n = all_players(pls, 128); float bs = 1e30f;
    float own[3]; int ownOk = player_vehicle(pl) && vehicle_pos(player_vehicle(pl), own);
    for (int k = 0; k < n; k++) {
        if (player_team(pls[k]) != 3 - team) continue;
        char *es = player_soldier(pls[k]), *ev = player_vehicle(pls[k]); float p[3];
        if (!es) continue;
        int kd = ev ? vehicle_kind(ev) : -1;
        if (ev && (kd == VK_TANK || kd == VK_IFV || kd == VK_AA || kd == VK_JET)) continue;   // (a machine gun does nothing to armour)
        if (ev) { if (!vehicle_pos(ev, p)) continue; p[1] += 1.0f; } else { if (!safe_read(es + OFF_SOLDIER_POS, p, 12)) continue; p[1] += 1.2f; }
        float dx = p[0] - gp[0], dy = p[1] - gp[1], dz = p[2] - gp[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > (ev ? 250.0f : 150.0f) || d < 3.0f) continue;
        float score = (ev ? 1000.0f : 2000.0f) + d - (pls[k] == g_gnTarget[i] ? 500.0f : 0.0f);
        if (score >= bs || !gun_sees(gp, p, d, ev != NULL, ownOk ? own : NULL)) continue;
        bs = score; best = pls[k]; memcpy(tp, p, 12);
    }
    return best;
}
static void gunner_tick(void)
{
    char nm[40], tn[40];
    for (int i = 0; i < H->botCount; i++) {
        char *pl = H->bots[i], *veh = player_vehicle(pl);
        if (!veh || !player_soldier(pl) || rd32(pl + 0x14e0) == 0) { if (g_gnVeh[i]) { g_gnVeh[i] = NULL; g_gnGun[i] = NULL; } if (!veh) g_turOn[i] = 0; continue; }
        if (g_gnVeh[i] != veh) { g_gnVeh[i] = veh; g_gnGun[i] = NULL; g_gnStep[i] = 0; g_gnRetryAt[i] = 0; }
        if (!g_gnGun[i]) {   // find the seat's gun: nudge an axis, see which weapon moved
            if (H->frame < g_gnRetryAt[i]) { g_turOn[i] = 0; continue; }
            float vp[3]; if (!vehicle_pos(veh, vp)) continue;
            if (g_gnStep[i] == 0 || g_gnStep[i] == 2) {   // 0: before the yaw nudge, 2: before the pitch nudge - snapshot the weapons near it
                static char *vw[MAX_VWEAPONS]; static int nvw; LONG nn = InterlockedExchange(&g_vwScanN, -1);
                if (nn >= 0) { nvw = nn; for (int k = 0; k < nn; k++) vw[k] = g_vwScan[k]; }
                if (g_gnStep[i] == 0) { g_gnCandN[i] = 0;
                    for (int k = 0; k < nvw && g_gnCandN[i] < 24; k++) { float d[3], p[3];
                        if (!vweapon_dir(vw[k], d, p) || (p[0] - vp[0]) * (p[0] - vp[0]) + (p[2] - vp[2]) * (p[2] - vp[2]) > 7.0f * 7.0f || fabsf(p[1] - vp[1]) > 6.0f) continue;
                        int drv = 0;   // (not the driver's turret - it may be moving as the gunner nudges)
                        for (int b = 0; b < H->botCount && !drv; b++) { float d2[3], p2[3];
                            if (g_tgFor[b] == veh && vweapon_dir(g_tgGun[b], d2, p2) && d[0] * d2[0] + d[1] * d2[1] + d[2] * d2[2] > 0.9995f) drv = 1; }
                        if (!drv) g_gnCand[i][g_gnCandN[i]++] = vw[k]; } }
                for (int k = 0; k < g_gnCandN[i]; k++) { float d[3], p[3]; if (vweapon_dir(g_gnCand[i][k], d, p)) { g_gnCandYaw[i][k][0] = atan2f(d[0], d[2]); g_gnCandYaw[i][k][1] = asinf(d[1] > 1 ? 1 : d[1] < -1 ? -1 : d[1]); } }
                g_gnStep[i]++; g_gnAt[i] = H->frame;
            }
            g_turOn[i] = 1; g_turFire[i] = 0;
            g_turYaw[i] = g_gnStep[i] == 1 ? 0.4f : 0; g_turPitch[i] = g_gnStep[i] == 3 ? 0.4f : 0;
            if (H->frame - g_gnAt[i] < 20) continue;
            int ax = g_gnStep[i] == 1 ? 0 : 1, best = -1; float bd = 0.03f;   // (~2 deg)
            for (int k = 0; k < g_gnCandN[i]; k++) { float d[3], p[3]; if (!vweapon_dir(g_gnCand[i][k], d, p)) continue;
                float now = ax ? asinf(d[1] > 1 ? 1 : d[1] < -1 ? -1 : d[1]) : atan2f(d[0], d[2]), dd = now - g_gnCandYaw[i][k][ax];
                while (dd > 3.14159265f) dd -= 6.2831853f; while (dd < -3.14159265f) dd += 6.2831853f;
                if (fabsf(dd) > bd) { bd = fabsf(dd); best = k; g_gnSign[i][ax] = dd > 0 ? 1.0f : -1.0f; } }
            if (ax == 0) {
                if (best < 0) { g_gnStep[i] = 0; g_gnRetryAt[i] = H->frame + 15 * 60; g_turOn[i] = 0;
                                bot_log("gunner: %s's seat %d - no gun turned (a passenger seat?)", player_name(pl, nm, sizeof nm), (int)rd32(pl + 0x14e0)); continue; }
                g_gnGun[i] = NULL; g_gnCand[i][0] = g_gnCand[i][best]; g_gnCandN[i] = 1; g_gnStep[i] = 2; continue;   // (the pitch next, on that one)
            }
            if (best < 0) g_gnSign[i][1] = 1.0f;   // (no pitch seen: a level gun - up = +)
            g_gnGun[i] = g_gnCand[i][0]; g_gnStep[i] = 0; g_turYaw[i] = g_turPitch[i] = 0;
            bot_log("gunner: %s works seat %d's gun %p (yaw %+.0f, pitch %+.0f)", player_name(pl, nm, sizeof nm), (int)rd32(pl + 0x14e0), g_gnGun[i], g_gnSign[i][0], g_gnSign[i][1]);
            continue;
        }
        float gf[3], gp[3];
        if (!vweapon_dir(g_gnGun[i], gf, gp)) { g_gnGun[i] = NULL; continue; }
        float tp[3]; char *t = gunner_target(i, (float[3]){gp[0], gp[1] + 0.3f, gp[2]}, tp);
        if (!t) { g_turOn[i] = 0; g_gnTarget[i] = NULL; continue; }
        if (t != g_gnTarget[i]) { g_gnTarget[i] = t; bot_log("gunner: %s aims at %s", player_name(pl, nm, sizeof nm), player_name(t, tn, sizeof tn)); }
        float dx = tp[0] - gp[0], dz = tp[2] - gp[2], hd = sqrtf(dx * dx + dz * dz), tf = hd / 600.0f;
        float wantYaw = atan2f(dx, dz), wantPitch = atan2f(tp[1] + 0.5f * 9.81f * tf * tf - gp[1], hd);
        float ey = wantYaw - atan2f(gf[0], gf[2]); while (ey > 3.14159265f) ey -= 6.2831853f; while (ey < -3.14159265f) ey += 6.2831853f;
        float ep = wantPitch - asinf(gf[1] > 1 ? 1 : gf[1] < -1 ? -1 : gf[1]);
        float uy = g_gnSign[i][0] * ey * 1.5f, up = g_gnSign[i][1] * ep * 2.0f;
        g_turOn[i] = 1; g_turYaw[i] = uy > 0.6f ? 0.6f : uy < -0.6f ? -0.6f : uy; g_turPitch[i] = up > 0.5f ? 0.5f : up < -0.5f ? -0.5f : up;
        if (fabsf(ey) < 0.052f && fabsf(ep) < 0.052f && H->frame - g_gnShotAt[i] > 40) { g_gnShotAt[i] = H->frame; g_turFire[i] = 20; }
    }
}
// ---- Helicopter flight (BF3 heli pilot; 2026-11-05, Conquest): the Pilot in a helicopter's seat 0 flies it. Attitude / position from the
// vehicle transform (rows right / up / forward, position +12). Phases: 0 take-off (collective up till 8 m off the ground), 1 calibration
// (each axis nudged 0.4 s; which way the heading / pitch / roll went = that axis' sign - shared by every Pilot), 2 flight: altitude held at
// the higher of 35 m over the ground below / ahead and 30 m over the goal (vertical speed control on the collective), the nose turned at the
// goal (pedals), pitched down for speed (speed wanted ~ distance x 0.15, up to 25 m/s, 0 near it), roll held level. An obstacle ahead
// within 60 m: climb. At the goal: hover over it.
static unsigned char g_hfPhase[MAX_BOTS]; static unsigned g_hfAt[MAX_BOTS]; static char *g_hfVeh[MAX_BOTS];
static float g_hfStart[MAX_BOTS][4], g_hfLast[MAX_BOTS][3], g_hfVel[MAX_BOTS][3]; static unsigned g_hfLastAt[MAX_BOTS];
static float g_hfSign[4];   // yaw, pitch, roll (1 / -1, 0 = not known yet); [3] unused
static int g_hfCalAxis[MAX_BOTS];
static float heli_ground_below(const float *p, float ahead_x, float ahead_z)
{
    float a[3] = {p[0] + ahead_x, p[1] - 3.0f, p[2] + ahead_z}, b[3] = {a[0], p[1] - 400.0f, a[2]}, h[3];
    return ray_hit(a, b, h, NULL) ? h[1] : p[1] - 400.0f;
}
static void heli_fly(int i, char *veh, const float *goal, int hover)
{
    char nm[40], vn[48]; float m[16];
    if (!vehicle_transform(veh, m)) return;
    float *pos = m + 12, f[3] = {m[8], m[9], m[10]}, r[3] = {m[0], m[1], m[2]};
    if (g_hfVeh[i] != veh) { g_hfVeh[i] = veh; g_hfPhase[i] = 0; g_hfAt[i] = H->frame; memcpy(g_hfStart[i], pos, 12); g_hfLastAt[i] = 0; memset(g_hfVel[i], 0, 12);
                             bot_log("heli: %s takes off in its %s", player_name(H->bots[i], nm, sizeof nm), vehicle_name(veh, vn, sizeof vn)); }
    if (!g_hfLastAt[i] || H->frame - g_hfLastAt[i] >= 6) {   // velocity, 10 x a second
        if (g_hfLastAt[i]) { float dt = (H->frame - g_hfLastAt[i]) / 60.0f; for (int k = 0; k < 3; k++) g_hfVel[i][k] = g_hfVel[i][k] * 0.5f + 0.5f * (pos[k] - g_hfLast[i][k]) / dt; }
        memcpy(g_hfLast[i], pos, 12); g_hfLastAt[i] = H->frame;
    }
    float heading = atan2f(f[0], f[2]), pitch = asinf(f[1] > 1 ? 1 : f[1] < -1 ? -1 : f[1]), roll = asinf(r[1] > 1 ? 1 : r[1] < -1 ? -1 : r[1]);
    float ground = heli_ground_below(pos, 0, 0), agl = pos[1] - ground, vy = g_hfVel[i][1];
    g_hcOn[i] = 1; g_hcFire[i] = 0;
    g_hcUp[i] = g_hcDown[i] = g_hcYaw[i] = g_hcPitch[i] = g_hcRoll[i] = 0;
    if (g_hfPhase[i] == 0) {   // take-off
        g_hcUp[i] = 1.0f;
        if (agl > 8.0f || H->frame - g_hfAt[i] > 10 * 60) { g_hfPhase[i] = (g_hfSign[0] && g_hfSign[1] && g_hfSign[2]) ? 2 : 1; g_hfAt[i] = H->frame; g_hfCalAxis[i] = -1; }
        return;
    }
    // (altitude hold - every phase from here: up when below, down when above, by the climb rate wanted)
    float ahead = heli_ground_below(pos, f[0] * 40.0f, f[2] * 40.0f), want = (ground > ahead ? ground : ahead) + 35.0f;
    if (goal && goal[1] + 30.0f > want) want = goal[1] + 30.0f;
    {   // an obstacle ahead within 60 m at our height: climb over it
        float a[3] = {pos[0] + f[0] * 6.0f, pos[1], pos[2] + f[2] * 6.0f}, b[3] = {pos[0] + f[0] * 60.0f, pos[1], pos[2] + f[2] * 60.0f}, h[3];
        if (ray_hit(a, b, h, NULL)) want = pos[1] + 25.0f;
    }
    if (g_hfPhase[i] == 1) want = g_hfStart[i][1] + 15.0f;
    float vyWant = (want - pos[1]) * 0.4f; vyWant = vyWant > 6 ? 6 : vyWant < -4 ? -4 : vyWant;
    float cu = (vyWant - vy) * 0.5f;
    if (cu > 0) g_hcUp[i] = cu > 1 ? 1 : cu; else g_hcDown[i] = -cu > 1 ? 1 : -cu;
    if (g_hfPhase[i] == 1) {   // calibration: yaw, pitch, roll in turn - 0.4 s nudge, 1.2 s to settle
        static float before[MAX_BOTS];
        int ax = g_hfSign[0] == 0 ? 0 : g_hfSign[1] == 0 ? 1 : g_hfSign[2] == 0 ? 2 : 3;
        if (ax == 3) { g_hfPhase[i] = 2; bot_log("heli: %s - controls learned (yaw %+.0f, pitch %+.0f, roll %+.0f) - on to the objective", player_name(H->bots[i], nm, sizeof nm), g_hfSign[0], g_hfSign[1], g_hfSign[2]); return; }
        float now = ax == 0 ? heading : ax == 1 ? pitch : roll;
        if (g_hfCalAxis[i] != ax) { g_hfCalAxis[i] = ax; g_hfAt[i] = H->frame; before[i] = now; }
        unsigned t = H->frame - g_hfAt[i];
        if (t < 24) { if (ax == 0) g_hcYaw[i] = 0.6f; else if (ax == 1) g_hcPitch[i] = 0.6f; else g_hcRoll[i] = 0.6f; return; }
        if (t == 24 || t == 25) {
            float d = now - before[i]; while (d > 3.14159265f) d -= 6.2831853f; while (d < -3.14159265f) d += 6.2831853f;
            if (fabsf(d) > 0.02f) { g_hfSign[ax] = d > 0 ? 1.0f : -1.0f;
                bot_log("heli: %s axis calibrated - +input turns it %s (%.2f rad in 0.4 s)", ax == 0 ? "yaw" : ax == 1 ? "pitch" : "roll", d > 0 ? "+" : "-", d); }
            else if (t == 25) g_hfAt[i] = H->frame;   // (nothing seen: again)
        }
        // settle: level it with what is known
        if (g_hfSign[1]) g_hcPitch[i] = g_hfSign[1] * (0 - pitch) * 3.0f;
        if (g_hfSign[2]) g_hcRoll[i] = g_hfSign[2] * (0 - roll) * 3.0f;
        if (t > 96) g_hfCalAxis[i] = -1;   // (no answer in 1.6 s: nudge again)
        return;
    }
    // flight
    float gx = goal ? goal[0] : pos[0], gz = goal ? goal[2] : pos[2], dx = gx - pos[0], dz = gz - pos[2], dist = sqrtf(dx * dx + dz * dz);
    float hw = dist > 15.0f ? atan2f(dx, dz) : heading, ey = hw - heading;
    while (ey > 3.14159265f) ey -= 6.2831853f; while (ey < -3.14159265f) ey += 6.2831853f;
    float u = g_hfSign[0] * ey * 1.2f; g_hcYaw[i] = u > 1 ? 1 : u < -1 ? -1 : u;
    float vf = g_hfVel[i][0] * sinf(heading) + g_hfVel[i][2] * cosf(heading);
    float vWant = hover || dist < 25.0f ? 0.0f : dist * 0.15f; if (vWant > 25.0f) vWant = 25.0f;
    if (fabsf(ey) > 0.6f) vWant *= 0.3f;   // (turning: slow)
    float pWant = -(vWant - vf) * 0.03f; pWant = pWant > 0.2f ? 0.2f : pWant < -0.3f ? -0.3f : pWant;
    u = g_hfSign[1] * (pWant - pitch) * 3.0f; g_hcPitch[i] = u > 1 ? 1 : u < -1 ? -1 : u;
    u = g_hfSign[2] * (0 - roll) * 3.0f; g_hcRoll[i] = u > 1 ? 1 : u < -1 ? -1 : u;
    static unsigned said[MAX_BOTS];
    if (H->frame - said[i] > 600) { said[i] = H->frame; bot_log("heli: %s at %.0f m over the ground, %.0f m from its goal, %.0f m/s (wants %.0f)", player_name(H->bots[i], nm, sizeof nm), agl, dist, vf, vWant); }
}
static int mode_goal(int i, const float *from, float *out);
static void pilot_tick(void)
{
    char nm[40], vn[48];
    for (int i = 0; i < H->botCount; i++) {
        if (!is_pilot_bot(i) || i == g_pilotTest) continue;
        char *pl = H->bots[i], *so = player_soldier(pl);
        BotDrive *d = DRIVE(i);
        if (!so) { g_vpathN[i] = 0; continue; }
        char *veh = player_vehicle(pl);
        if (!veh) g_hcOn[i] = 0;
        if (!veh) {   // on foot: get into a ride (one try every 3 s)
            if (H->frame - g_pilotRideAt[i] < 180 || g_reviving[i] || g_giveOn[i]) continue;
            g_pilotRideAt[i] = H->frame;
            char *v = pilot_pick_ride(i);
            if (v && bot_board(i, v)) { bot_log("pilot: %s takes a %s (%s)", player_name(pl, nm, sizeof nm), vehicle_name(v, vn, sizeof vn), kVKName[vehicle_kind(v)]); g_vpathN[i] = 0; }
            continue;
        }
        if (rd32(pl + 0x14e0) != 0) continue;   // not the driver's seat
        int kind = vehicle_kind(veh);
        {   float hf = vehicle_health_frac(veh);
            if (hf >= 0 && hf < 0.30f && !g_bailed[i]) {   // BF3 "Get out!" at 30%: bot riders bail, the Pilot rides it down
                g_bailed[i] = veh; bot_log("pilot: %s's %s is at %.0f%% - riders get out", player_name(pl, nm, sizeof nm), vehicle_name(veh, vn, sizeof vn), hf * 100.0f);
                for (int b = 0; b < H->botCount; b++) if (b != i && player_vehicle(H->bots[b]) == veh) bot_exit_vehicle(b);
            }
            if (hf >= 0 && hf < 0.50f && H->frame - g_repairCallAt[i] > 30 * 60) { g_repairCallAt[i] = H->frame; repair_call(i, veh); }   // "Need repair"
            if (hf >= 0.75f) g_bailed[i] = NULL;
        }
        if (kind == VK_ATTACK_HELI || kind == VK_TRANSPORT_HELI) {   // the squad's flag / the mode's objective (else the nearest not ours) - hover over it
            float hp[3], g[3]; int team = player_team(pl), defend = 0, f = squad_objective(team, player_squad(pl), &defend), ok = 0;
            if (vehicle_pos(veh, hp)) {
                if (f >= 0 && flag_pos(f, g)) ok = 1;
                if (!ok) { float bd = 1e30f; for (int k = 0; k < g_flagN; k++) { float q[3]; if (flag_pos(k, q) && !flag_ours(k, team)) { float dd = (q[0] - hp[0]) * (q[0] - hp[0]) + (q[2] - hp[2]) * (q[2] - hp[2]); if (dd < bd) { bd = dd; memcpy(g, q, 12); ok = 1; } } } }
                if (!ok) ok = mode_goal(i, hp, g);
            }
            heli_fly(i, veh, ok ? g : NULL, 0);
            continue;
        }
        g_hcOn[i] = 0;
        if (kind == VK_TANK || kind == VK_IFV) tank_gun(i, veh); else g_turOn[i] = 0;
        if (kind != VK_TANK && kind != VK_IFV && kind != VK_LIGHT && kind != VK_AA && kind != VK_BOAT) { d->fwd = d->turn = 0; continue; }   // (aircraft: not yet)
        float vp[3];
        if (!vehicle_pos(veh, vp)) continue;
        if (g_rideFor[i]) {   // the ride board: to the caller, wait up to 15 s (until it is aboard), then its own job
            char *c = g_rideFor[i];
            if (player_vehicle(c) == veh || !player_soldier(c) || H->frame > g_rideUntil[i] || (g_rideWaitAt[i] && H->frame - g_rideWaitAt[i] > 15 * 60)) {
                bot_log("ride: %s %s", player_name(pl, nm, sizeof nm), player_vehicle(c) == veh ? "has its passenger - off it goes" : "gives up the pickup");
                g_rideFor[i] = NULL;
            } else {
                if (drive_vehicle(i, veh, g_ridePos[i][0], g_ridePos[i][2], 8.0f, -1) && !g_rideWaitAt[i]) { g_rideWaitAt[i] = H->frame; bot_log("ride: %s is at the pickup", player_name(pl, nm, sizeof nm)); }
                continue;
            }
        }
        // where: its squad's flag (else the nearest not ours)
        int team = player_team(pl), defend = 0, f = squad_objective(team, player_squad(pl), &defend);
        float fp[3], bd = 1e30f;
        if (f < 0) for (int k = 0; k < g_flagN; k++) if (flag_pos(k, fp) && !flag_ours(k, team)) { float dd = (fp[0] - vp[0]) * (fp[0] - vp[0]) + (fp[2] - vp[2]) * (fp[2] - vp[2]); if (dd < bd) { bd = dd; f = k; } }
        if (f < 0 || !flag_pos(f, fp)) {   // no flag (Rush / Obliteration / TDM - BF3 rush_pilot_drive: "they are just sticking still in their tanks";
            // the user, 2026-11-05: a Pilot sat in a jeep with a gunner at its base): to the mode's objective
            float g[3];
            if (mode_goal(i, vp, g)) {
                static unsigned said[MAX_BOTS]; if (H->frame - said[i] > 30 * 60) { said[i] = H->frame; bot_log("pilot: %s drives its %s to the objective at (%.0f, %.0f), %.0f m", player_name(pl, nm, sizeof nm), vehicle_name(veh, vn, sizeof vn), g[0], g[2], sqrtf((g[0] - vp[0]) * (g[0] - vp[0]) + (g[2] - vp[2]) * (g[2] - vp[2]))); }
                drive_vehicle(i, veh, g[0], g[2], PILOT_ARRIVE, -1); continue;
            }
            d->on = 1; d->manual = 1; d->fwd = d->turn = 0; continue;
        }
        if (kind == VK_LIGHT) { taxi_job(i, veh, vp); continue; }   // (BF3: a Pilot's jeep is a taxi)
        if (kind == VK_BOAT) {   // BF3 boat taxi: to the landing for its flag; landed -> all out (the Pilot then takes a land vehicle there)
            float w[3], gx = fp[0], gz = fp[2];
            {   // BF3: a free tank / IFV of ours on land (1.5 km) - the boat lands by it instead, and the Pilot takes it
                static char *armourFor[MAX_BOTS]; char *best = NULL; float bd = 1500.0f, ap[3];
                int riders = 0; for (int b = 0; b < H->botCount; b++) if (b != i && player_vehicle(H->bots[b]) == veh) riders++;
                for (int k = 0; k < g_vregN && !riders; k++) {   // (an empty boat only: riders want their flag)
                    char *v = g_vreg[k]; int kd = vehicle_kind(v); float q[3];
                    if ((kd != VK_TANK && kd != VK_IFV) || vehicle_team(v) != team || vehicle_occupied(v) || vehicle_bad(v) || (v != armourFor[i] && vehicle_boxed_in(v)) || !vehicle_pos(v, q)) continue;
                    if (g_nav && nav_is_water(g_nav, q[0], q[1], q[2])) continue;
                    float dd = sqrtf((q[0] - vp[0]) * (q[0] - vp[0]) + (q[2] - vp[2]) * (q[2] - vp[2]));
                    if (v == armourFor[i]) dd *= 0.5f;   // (the one it is sailing for stays its pick)
                    if (dd < bd) { bd = dd; best = v; memcpy(ap, q, 12); }
                }
                if (best) {
                    gx = ap[0]; gz = ap[2];
                    if (armourFor[i] != best) { char vn2[48]; armourFor[i] = best; bot_log("boat: %s sails for a free %s %.0f m away", player_name(pl, nm, sizeof nm), vehicle_name(best, vn2, sizeof vn2), bd); }
                } else armourFor[i] = NULL;
            }
            if (!boat_landing(vp, gx, gz, w)) { w[0] = gx; w[2] = gz; }
            if (drive_vehicle(i, veh, w[0], w[2], 6.0f, f)) {
                bot_log("boat: %s has landed for flag #%d - everyone out", player_name(pl, nm, sizeof nm), f);
                for (int b = 0; b < H->botCount; b++) if (player_vehicle(H->bots[b]) == veh) bot_exit_vehicle(b);
            }
            continue;
        }
        if (flag_ours(f, team) && (kind == VK_TANK || kind == VK_IFV || kind == VK_AA)) {   // BF3 tank overwatch: hold a spot 60-140 m out on our half
            if (g_owFlag[i] != f + 1) {
                g_owFlag[i] = f + 1; g_owHave[i] = 0;
                float cx = 0, cz = 0; int cn = 0;   // our side: the team's centre
                for (int b = 0; b < H->botCount; b++) { char *bs = player_soldier(H->bots[b]); float bp[3]; if (bs && player_team(H->bots[b]) == team && safe_read(bs + OFF_SOLDIER_POS, bp, 12)) { cx += bp[0]; cz += bp[2]; cn++; } }
                float base = cn ? atan2f(cx / cn - fp[0], cz / cn - fp[2]) : 0;
                const unsigned char *tm = tank_mask();
                for (int t = 0; t < 18 && !g_owHave[i] && tm; t++) {
                    float a = base + ((t % 6) - 2.5f) * 0.35f, r = 60.0f + (t / 6) * 40.0f, sp[3];
                    if (!nav_mask_nearest(g_nav, tm, fp[0] + r * sinf(a), fp[2] + r * cosf(a), 10.0f, sp)) continue;
                    int taken = 0; for (int b = 0; b < H->botCount; b++) if (b != i && g_owHave[b] && (g_owPos[b][0] - sp[0]) * (g_owPos[b][0] - sp[0]) + (g_owPos[b][2] - sp[2]) * (g_owPos[b][2] - sp[2]) < 15.0f * 15.0f) taken = 1;
                    float e[3] = {sp[0], sp[1] + 2.5f, sp[2]}, fc[3] = {fp[0], fp[1] + 1.0f, fp[2]};
                    if (taken || !can_see(e, fc, sqrtf((fp[0] - sp[0]) * (fp[0] - sp[0]) + (fp[2] - sp[2]) * (fp[2] - sp[2])))) continue;
                    memcpy(g_owPos[i], sp, 12); g_owHave[i] = 1;
                }
                if (g_owHave[i]) bot_log("pilot: %s holds overwatch over flag #%d from %.0f m", player_name(pl, nm, sizeof nm), f, sqrtf((fp[0] - g_owPos[i][0]) * (fp[0] - g_owPos[i][0]) + (fp[2] - g_owPos[i][2]) * (fp[2] - g_owPos[i][2])));
            }
            if (g_owHave[i]) { drive_vehicle(i, veh, g_owPos[i][0], g_owPos[i][2], 4.0f, -1); continue; }
        } else g_owFlag[i] = 0;
        drive_vehicle(i, veh, fp[0], fp[2], PILOT_ARRIVE, f);
    }
}

// ---- Hit reactions (BF3 returning fire / cover_react): a bot whose health drops turns on the shooter (the enemy in sight
// facing it, else the nearest in sight within 150 m) and spots it; at COVER_BELOW health and up it fights back, below it
// runs for cover - a nav spot within 30 m of itself, 25 m+ from the shooter, that the shooter cannot see at chest and head
// height - and holds there until 6 s pass without a hit; hit twice there within 4 s -> it fights it out; no cover spot ->
// prone. A close threat (an enemy within 15 m in sight) is dealt with first whatever the bot was doing (not a human's order). ----
#define COVER_BELOW     65.0f
#define COVER_HOLD      (6 * 60)
#define CLOSE_THREAT    15.0f
static float g_lastHp[MAX_BOTS];
static unsigned g_hitAt[MAX_BOTS], g_coverHits[MAX_BOTS], g_coverHitAt[MAX_BOTS];
static unsigned char g_inCover[MAX_BOTS];
static char *g_shooter[MAX_BOTS];
static int rush_is_op(int i);
// ---- Spotting (BF3 bot_spot): the target's ServerSpottingTargetComponent (vt +0x1d8e920, on its soldier - or its vehicle)
// marked by the game's own markSpotted 0x2a2ca0(component, spotter player, 0): the spotter stored at +0x88, a ~7 s timer at
// +0x78, state 1 at +0x7c - what a human's Q ends in (VERIFIED with the user 2026-11-05: the red marker shows). BF3's rules: a
// bot spots what it sees (fight acquisition) unless a bot spotted it in the last 8 s, and whoever shoots it (every 3 s).
#define SPOT_COOLDOWN_FRAMES (8 * 60)
static char *g_spottedWho[64]; static unsigned g_spottedAt[64];
static char *spot_component(char *ent)
{
    for (int q = 0; ent && q < 0x1400 / 8; q++) { char *p = (char *)rd64(ent + q * 8); if (p > (char *)0x10000 && rd64(p) == (uint64_t)EXE(0x01d8e920)) return p; }
    return NULL;
}
static int bot_spot(char *spotter, char *target, int force)
{
    int slot = -1, freeK = -1, oldK = 0;
    for (int k = 0; k < 64; k++) { if (g_spottedWho[k] == target) slot = k; else if (!g_spottedWho[k] && freeK < 0) freeK = k; if (g_spottedAt[k] < g_spottedAt[oldK]) oldK = k; }
    if (slot >= 0 && !force && H->frame - g_spottedAt[slot] < SPOT_COOLDOWN_FRAMES) return 0;   // (spotted by a bot just now)
    char *ent = player_vehicle(target), *comp = ent ? spot_component(ent) : NULL, a[40], b[40];
    if (!comp) { ent = player_soldier(target); comp = spot_component(ent); }
    if (!comp) return 0;
    typedef void (*MarkSpotted_t)(void *comp, void *spotter, char kind);
    ((MarkSpotted_t)EXE(0x002a2ca0))(comp, spotter, 0);
    if (slot < 0) slot = freeK >= 0 ? freeK : oldK;
    g_spottedWho[slot] = target; g_spottedAt[slot] = H->frame ? H->frame : 1;
    bot_log("spot: %s spotted %s (timer %.1f s)", player_name(spotter, a, sizeof a), player_name(target, b, sizeof b), *(float *)(comp + 0x78));
    return 1;
}
static float g_coverPos[MAX_BOTS][3];
static float soldier_health(char *so);
static int can_see(const float *eye, const float *tgt, float dist);
// ---- Damage events (the onDamage probe): who hit each bot last, and BF3's aim stats - per class, rounds fired in fights (the
// magazine going down), hits, kills / deaths and time to kill, logged every minute. ----
#define AS_CLASSES 6
static const char *kAsClass[AS_CLASSES] = {"Medic", "Engineer", "Support", "Recon", "Pilot", "human"};
static unsigned g_asShots[AS_CLASSES], g_asHits[AS_CLASSES], g_asKills[AS_CLASSES], g_asDeaths[AS_CLASSES], g_asTtkN[AS_CLASSES];
static double g_asTtk[AS_CLASSES];
static char *g_dmgBy[MAX_BOTS], *g_dmgSo[MAX_BOTS]; static unsigned g_dmgAt[MAX_BOTS], g_dmgFirst[MAX_BOTS];
static int as_class_of(char *pl)
{
    char nm[40]; if (!pl || bot_index(pl) < 0) return 5;
    player_name(pl, nm, sizeof nm);
    return strstr(nm, "Pilot") ? 4 : strstr(nm, "Medic") ? 0 : strstr(nm, "Engineer") ? 1 : strstr(nm, "Support") ? 2 : strstr(nm, "Recon") ? 3 : 5;
}
static void damage_seen(char *victimSoldier, char *attacker, float dmg)
{
    char *pls[128]; int n = all_players(pls, 128), ok = 0;
    for (int k = 0; k < n && !ok; k++) if (pls[k] == attacker) ok = 1;
    if (!ok) attacker = NULL;
    for (int i = 0; i < H->botCount; i++) {
        if (player_soldier(H->bots[i]) != victimSoldier) continue;
        if (g_dmgSo[i] != victimSoldier) { g_dmgSo[i] = victimSoldier; g_dmgFirst[i] = H->frame; }
        if (attacker && attacker != H->bots[i]) { g_dmgBy[i] = attacker; g_dmgAt[i] = H->frame; }
        break;
    }
    if (attacker && dmg > 0 && dmg < 1000.0f) g_asHits[as_class_of(attacker)]++;
}
static void aim_stats_tick(void)
{
    static char *lastSo[MAX_BOTS]; static int lastMag[MAX_BOTS] = {[0 ... MAX_BOTS - 1] = -1};
    for (int i = 0; i < H->botCount; i++) {
        char *so = player_soldier(H->bots[i]);
        if (lastSo[i] && !so) {   // died: a death for its class, a kill for whoever hit it last (within 5 s)
            g_asDeaths[as_class_of(H->bots[i])]++;
            if (g_dmgBy[i] && H->frame - g_dmgAt[i] < 5 * 60) { int k = as_class_of(g_dmgBy[i]); g_asKills[k]++; if (g_dmgSo[i] == lastSo[i]) { g_asTtk[k] += (H->frame - g_dmgFirst[i]) / 60.0; g_asTtkN[k]++; } }
            g_dmgBy[i] = NULL;
        }
        lastSo[i] = so;
        int mag, res; static unsigned rdOk, rdFail, rdNeg;
        if (so && DRIVE(i)->enemy) { if (player_ammo(H->bots[i], &mag, &res) && mag >= 0) rdOk++; else if (mag < 0) rdNeg++; else rdFail++; }
        if (so && DRIVE(i)->enemy && player_ammo(H->bots[i], &mag, &res) && mag >= 0) { if (lastMag[i] >= 0 && mag < lastMag[i] && lastMag[i] - mag <= 5) g_asShots[as_class_of(H->bots[i])] += lastMag[i] - mag; lastMag[i] = mag; }
        else lastMag[i] = -1;
        if (i == 0 && H->frame % (60 * 60) == 16) { bot_log("aimstats: ammo reads in fights ok %u, -1 %u, failed %u", rdOk, rdNeg, rdFail); rdOk = rdNeg = rdFail = 0; }
    }
    if (H->frame % (60 * 60) != 17) return;
    for (int k = 0; k < AS_CLASSES; k++) {
        if (!g_asShots[k] && !g_asKills[k] && !g_asDeaths[k] && !g_asHits[k]) continue;
        bot_log("aimstats: %-8s %u kills %u deaths (K/D %.2f), time to kill %.1f s | hits/rounds %u/%u (%.0f%%)", kAsClass[k], g_asKills[k], g_asDeaths[k],
                g_asDeaths[k] ? (float)g_asKills[k] / g_asDeaths[k] : (float)g_asKills[k], g_asTtkN[k] ? g_asTtk[k] / g_asTtkN[k] : 0.0, g_asHits[k], g_asShots[k], g_asShots[k] ? 100.0f * g_asHits[k] / g_asShots[k] : 0.0f);
    }
}
static char *who_hit(int i, const float *me)
{
    if (g_dmgBy[i] && H->frame - g_dmgAt[i] < 2 * 60 && player_soldier(g_dmgBy[i])) return g_dmgBy[i];   // (the real shooter, from the damage event)
    char *pl[128]; int n = all_players(pl, 128), team = player_team(H->bots[i]);
    char *best = NULL, *facing = NULL; float bd = 150.0f, fd = 150.0f;
    float eye[3] = {me[0], me[1] + 1.6f, me[2]};
    for (int k = 0; k < n; k++) {
        char *es = player_team(pl[k]) == 3 - team ? player_soldier(pl[k]) : NULL; float ep[3], ey;
        if (!es || !safe_read(es + OFF_SOLDIER_POS, ep, 12)) continue;
        float dx = me[0] - ep[0], dz = me[2] - ep[2], d = sqrtf(dx * dx + dz * dz);
        if (d >= bd && d >= fd) continue;
        float eeye[3] = {ep[0], ep[1] + 1.6f, ep[2]};
        if (!can_see(eeye, eye, d)) continue;
        if (d < bd) { bd = d; best = pl[k]; }
        if (safe_read(es + OFF_SOLDIER_YAW, &ey, 4) && d < fd && d > 0.1f && (dx * sinf(ey) + dz * cosf(ey)) / d > 0.95f) { fd = d; facing = pl[k]; }
    }
    return facing ? facing : best;
}
static int cover_spot(const float *me, const float *threat, float *out)
{
    if (!g_nav || g_navBuilding) return 0;
    float best[3]; float bd = 1e30f; int have = 0;
    for (int k = 0; k < 24; k++) {
        float a = k * 0.2618f, r = 6.0f + (k % 4) * 8.0f, p[3];
        if (!nav_snap(g_nav, me[0] + r * sinf(a), me[1], me[2] + r * cosf(a), p) || fabsf(p[1] - me[1]) > 4.0f) continue;
        float tdx = p[0] - threat[0], tdz = p[2] - threat[2];
        if (tdx * tdx + tdz * tdz < 25.0f * 25.0f && (me[0] - threat[0]) * (me[0] - threat[0]) + (me[2] - threat[2]) * (me[2] - threat[2]) >= 25.0f * 25.0f) continue;
        float te[3] = {threat[0], threat[1] + 1.6f, threat[2]}, chest[3] = {p[0], p[1] + 1.1f, p[2]}, head[3] = {p[0], p[1] + 1.6f, p[2]}, h[3], nr[3];
        if (ray_hit(te, chest, h, nr) <= 0 || ray_hit(te, head, h, nr) <= 0) continue;   // seen: no cover
        float dd = (p[0] - me[0]) * (p[0] - me[0]) + (p[2] - me[2]) * (p[2] - me[2]);
        if (dd < bd) { bd = dd; memcpy(best, p, 12); have = 1; }
    }
    if (have) memcpy(out, best, 12);
    return have;
}
static unsigned char g_passive[MAX_BOTS];   // "passive <bot#> 1": never fights or reacts to hits (test bots - spotting research)
static void hit_tick(void)
{
    char nm[40], sn[40];
    for (int i = 0; i < H->botCount; i++) {
        if (g_passive[i]) continue;
        BotDrive *d = DRIVE(i);
        char *pl = H->bots[i], *so = player_soldier(pl);
        float me[3];
        if (!so || player_vehicle(pl) || !safe_read(so + OFF_SOLDIER_POS, me, 12)) { g_lastHp[i] = 0; g_inCover[i] = 0; g_prone[i] = 0; continue; }
        float hp = soldier_health(so);
        int hit = g_lastHp[i] > 0 && hp > 0 && hp < g_lastHp[i] - 1.0f;
        g_lastHp[i] = hp;
        // close threat: an enemy within 15 m in sight - first, whatever the bot was doing (5 x a second)
        int onPanel = rush_is_op(i);   // (BF3 rush_panel_bot: the bot on an M-COM's panel - arming / defusing comes first, no fights / cover;
                                       //  the close threat here and the panel code fought over a defender 5 x a second - it drifted 40 m off, 11:18)
        if (!d->enemy && (H->frame + i) % 12 == 0 && !g_inCover[i] && !onPanel) {
            char *pls[128]; int n = all_players(pls, 128), team = player_team(pl);
            float eye[3] = {me[0], me[1] + 1.6f, me[2]};
            for (int k = 0; k < n; k++) {
                char *es = player_team(pls[k]) == 3 - team ? player_soldier(pls[k]) : NULL; float ep[3];
                if (!es || !safe_read(es + OFF_SOLDIER_POS, ep, 12)) continue;
                float dd = sqrtf((ep[0] - me[0]) * (ep[0] - me[0]) + (ep[2] - me[2]) * (ep[2] - me[2]));
                float chest[3] = {ep[0], ep[1] + 1.2f, ep[2]};
                if (dd > CLOSE_THREAT || !can_see(eye, chest, dd)) continue;
                if (g_giveOn[i]) g_giveOn[i] = 0;
                if (g_placeAt[i]) g_placeAt[i] = 0;
                if (g_reviving[i]) end_revive(i, "a close threat");
                if (d->manual && !g_boardUntil[i] && !g_rocketVeh[i] && !g_gliding[i]) d->manual = 0;
                d->enemy = pls[k]; d->seenAt = H->frame;
                bot_log("fight: %s - close threat %s at %.0f m", player_name(pl, nm, sizeof nm), player_name(pls[k], sn, sizeof sn), dd);
                break;
            }
        }
        if (hit) {
            g_hitAt[i] = H->frame;
            char *sh = who_hit(i, me);
            if (g_inCover[i]) {   // hit in cover: twice within 4 s -> fight it out
                if (H->frame - g_coverHitAt[i] < 4 * 60) { g_inCover[i] = 0; d->manual = 0; d->mode = 0; bot_log("cover: %s is hit again in cover - fights it out", player_name(pl, nm, sizeof nm)); }
                g_coverHitAt[i] = H->frame;
            }
            if (sh) { static unsigned spottedAt[MAX_BOTS]; if (H->frame - spottedAt[i] > 3 * 60) { spottedAt[i] = H->frame; bot_spot(pl, sh, 1); } }   // (BF3: spot whoever shot it)
            if (sh && !g_inCover[i] && !onPanel) {
                g_shooter[i] = sh;
                float sp[3]; char *ss = player_soldier(sh);
                if (hp < COVER_BELOW && ss && safe_read(ss + OFF_SOLDIER_POS, sp, 12) && !d->manual) {
                    if (cover_spot(me, sp, g_coverPos[i])) {
                        g_inCover[i] = 1; g_coverHitAt[i] = 0;
                        d->enemy = NULL; d->aimOn = 0; d->nact = 0; d->on = 1; d->manual = 1; d->mode = 1; d->tx = g_coverPos[i][0]; d->tz = g_coverPos[i][2]; d->sprint = 1;
                        bot_log("cover: %s (%.0f hp) hit by %s - runs for cover %.0f m away", player_name(pl, nm, sizeof nm), hp, player_name(sh, sn, sizeof sn),
                                sqrtf((g_coverPos[i][0] - me[0]) * (g_coverPos[i][0] - me[0]) + (g_coverPos[i][2] - me[2]) * (g_coverPos[i][2] - me[2])));
                    } else if (!g_prone[i]) {   // no cover near: prone in the open
                        g_prone[i] = 1; d->nact = 0; d->enemy = sh; d->seenAt = H->frame;   // (the drive step presses prone)
                        bot_log("cover: %s has no cover from %s - goes prone", player_name(pl, nm, sizeof nm), player_name(sh, sn, sizeof sn));
                    }
                } else if (d->enemy != sh && !d->manual) {   // fight back
                    d->enemy = sh; d->seenAt = H->frame;
                    bot_log("fight: %s is hit by %s - returns fire", player_name(pl, nm, sizeof nm), player_name(sh, sn, sizeof sn));
                }
            }
        }
        if (g_inCover[i] && H->frame - g_hitAt[i] > COVER_HOLD) {   // 6 s without a hit: back to it
            g_inCover[i] = 0; d->manual = 0; d->mode = 0; d->sprint = 0;
            if (g_shooter[i] && player_soldier(g_shooter[i])) { d->enemy = g_shooter[i]; d->seenAt = H->frame; }
            bot_log("cover: %s leaves cover", player_name(pl, nm, sizeof nm));
        }
        if (g_prone[i] && H->frame - g_hitAt[i] > COVER_HOLD && !d->enemy) { g_prone[i] = 0; d->jumpStart = H->frame; d->jumpUntil = H->frame + 6; }   // up again
    }
}

// ---- Infantry v vehicles (BF3): no launcher and an enemy ground vehicle moving over 3 m/s within 40 m -> cover from it until it
// is gone, empty, out of range or out of sight 10 s; an enemy ground vehicle at or under 3 m/s, 6-30 m away and in sight ->
// a hand grenade at it, 2 a life. ----
static int g_nadeLife[MAX_BOTS]; static char *g_nadeSoldier[MAX_BOTS]; static unsigned g_nadeAt[MAX_BOTS];
static char *g_hideVeh[MAX_BOTS]; static unsigned g_hideSeen[MAX_BOTS];
static void vehicle_react_tick(void)
{
    char nm[40], vn[48];
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *pl = H->bots[i], *so = player_soldier(pl);
        if (so != g_nadeSoldier[i]) { g_nadeSoldier[i] = so; g_nadeLife[i] = 0; g_hideVeh[i] = NULL; }
        float me[3];
        if (!so || player_vehicle(pl) || !safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
        if (g_nadeAt[i]) {   // throwing: aim, grenade, done
            unsigned t = H->frame - g_nadeAt[i];
            if (t == 30) { d->nact = 1; d->act[0] = ACT_GRENADE; }
            if (t == 45) d->nact = 0;
            if (t > 120) { g_nadeAt[i] = 0; d->manual = 0; d->aimOn = 0; g_aimPtOn[i] = 0; }
            continue;
        }
        if (g_hideVeh[i]) {   // hiding from a vehicle
            float vp[3]; char *v = g_hideVeh[i];
            int gone = !vehicle_valid(v) || !vehicle_occupied(v) || !vehicle_pos(v, vp) || (vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2]) > 60.0f * 60.0f;
            float eye[3] = {me[0], me[1] + 1.6f, me[2]}, vc[3] = {vp[0], vp[1] + 1.5f, vp[2]};
            if (!gone && can_see(eye, vc, sqrtf((vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2])))) g_hideSeen[i] = H->frame;
            if (gone || H->frame - g_hideSeen[i] > 10 * 60) { g_hideVeh[i] = NULL; d->manual = 0; d->mode = 0; bot_log("cover: %s stops hiding from the vehicle", player_name(pl, nm, sizeof nm)); }
            continue;
        }
        if ((H->frame + i) % 30 || d->manual || g_giveOn[i] || g_inCover[i] || g_rocketVeh[i] || g_gliding[i]) continue;
        int launcher = kit_gadget_action(pl, "/u_rpg7") || kit_gadget_action(pl, "/u_smaw");
        int team = player_team(pl);
        for (int k = 0; k < g_vregN; k++) {
            char *v = g_vreg[k]; int kind = vehicle_kind(v);
            if (kind != VK_TANK && kind != VK_IFV && kind != VK_AA && kind != VK_LIGHT) continue;
            if (!vehicle_enemy_driver(v, team)) continue;
            float vp[3]; if (!vehicle_pos(v, vp) || !vehicle_on_ground(vp)) continue;
            float dd = sqrtf((vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2])), sp = vehicle_speed(v);
            float eye[3] = {me[0], me[1] + 1.6f, me[2]}, vc[3] = {vp[0], vp[1] + 1.5f, vp[2]};
            if (!launcher && sp > 3.0f && dd < 40.0f && can_see(eye, vc, dd)) {
                float cp[3];
                if (cover_spot(me, vp, cp)) {
                    g_hideVeh[i] = v; g_hideSeen[i] = H->frame;
                    d->enemy = NULL; d->aimOn = 0; d->nact = 0; d->on = 1; d->manual = 1; d->mode = 1; d->tx = cp[0]; d->tz = cp[2]; d->sprint = 1;
                    bot_log("cover: %s hides from a %s (%.0f m, %.0f m/s)", player_name(pl, nm, sizeof nm), vehicle_name(v, vn, sizeof vn), dd, sp);
                    break;
                }
            }
            if (sp <= 3.0f && dd >= 6.0f && dd <= 30.0f && g_nadeLife[i] < 2 && can_see(eye, vc, dd)) {
                g_nadeLife[i]++; g_nadeAt[i] = H->frame;
                d->enemy = NULL; d->on = 1; d->manual = 1; d->mode = 0; d->fwd = d->strafe = 0; d->aimOn = 1; d->aimAt[0] = 0;
                g_aimPtOn[i] = 1; g_aimPt[i][0] = vp[0]; g_aimPt[i][1] = vp[1] + dd * 0.08f; g_aimPt[i][2] = vp[2];   // (a little high for the arc)
                bot_log("fight: %s throws a grenade at a %s %.0f m away", player_name(pl, nm, sizeof nm), vehicle_name(v, vn, sizeof vn), dd);
                break;
            }
        }
    }
}

// ---- Trapped (BF3): a bot on foot that has not moved 3 m in 45 s while it has somewhere to go (objective / goto), or has no
// start node on the grid for 15 s, is respawned. ----
static float g_trapPos[MAX_BOTS][3]; static unsigned g_trapAt[MAX_BOTS], g_noNodeAt[MAX_BOTS];
static void trapped_tick(void)
{
    if (H->frame % 30) return;
    char nm[40];
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *so = player_soldier(H->bots[i]); float p[3], np[3];
        if (!so || player_vehicle(H->bots[i]) || !safe_read(so + OFF_SOLDIER_POS, p, 12) || g_hold[i] || d->enemy || g_inCover[i] || g_gliding[i] || (d->mode != 1 && d->mode != 3)) { g_trapAt[i] = H->frame; g_noNodeAt[i] = 0; continue; }
        if ((p[0] - g_trapPos[i][0]) * (p[0] - g_trapPos[i][0]) + (p[2] - g_trapPos[i][2]) * (p[2] - g_trapPos[i][2]) > 9.0f) { memcpy(g_trapPos[i], p, 12); g_trapAt[i] = H->frame; }
        int noNode = g_nav && !g_navBuilding && !nav_snap(g_nav, p[0], p[1], p[2], np);
        if (noNode && !g_noNodeAt[i]) g_noNodeAt[i] = H->frame; else if (!noNode) g_noNodeAt[i] = 0;
        if (H->frame - g_trapAt[i] > 45 * 60 || (g_noNodeAt[i] && H->frame - g_noNodeAt[i] > 15 * 60)) {
            bot_log("brain: %s is trapped at (%.0f, %.1f, %.0f) - %s, redeploying", player_name(H->bots[i], nm, sizeof nm), p[0], p[1], p[2], g_noNodeAt[i] ? "off the grid 15 s" : "not moved in 45 s");
            ((SoldierKill_t)rd64((void *)(rd64(so) + VT_SOLDIER_KILL)))(so, 1);
            g_trapAt[i] = H->frame; g_noNodeAt[i] = 0;
        }
    }
}

// ---- Local objective (BF3): after getting out of a vehicle (or a GoGoGo release) a bot takes the flag nearest to it - attacks
// it if not ours, guards it if ours - for up to 90 s, then its squad's objective again. ----
static int g_localFlag[MAX_BOTS]; static unsigned g_localUntil[MAX_BOTS];
static char *g_wasInVeh[MAX_BOTS];
static void local_objective_tick(void)
{
    for (int i = 0; i < H->botCount; i++) {
        char *v = player_vehicle(H->bots[i]), *so = player_soldier(H->bots[i]);
        if (g_wasInVeh[i] && !v && so && !is_pilot_bot(i)) {   // just got out
            float p[3], fp[3], bd = 1e30f; int best = -1;
            if (safe_read(so + OFF_SOLDIER_POS, p, 12))
                for (int k = 0; k < g_flagN; k++) if (flag_pos(k, fp)) { float dd = (fp[0] - p[0]) * (fp[0] - p[0]) + (fp[2] - p[2]) * (fp[2] - p[2]); if (dd < bd) { bd = dd; best = k; } }
            if (best >= 0) { g_localFlag[i] = best + 1; g_localUntil[i] = H->frame + 90 * 60; char nm[40]; bot_log("brain: %s got out - takes the nearest flag #%d (90 s)", player_name(H->bots[i], nm, sizeof nm), best); }
        }
        g_wasInVeh[i] = v;
        if (g_localFlag[i] && (H->frame > g_localUntil[i] || !so)) g_localFlag[i] = 0;
    }
}

// ---- Squad vehicles (BF3): for a flag 150 m+ away a squad takes one free own-side light vehicle / IFV within 50 m of its
// leader (120 m for 400 m+ trips); the leader drives, squad mates within 200 m come and board within 7 m; it leaves when all
// are in or after 15 s ("Go go go"), drives to the flag, and everyone gets out SQUAD_DROP short (then a local objective). ----
#define SQUAD_DROP 40.0f
typedef struct SquadRide { char *veh; int driver, flag; unsigned at, leaveAt; int state; } SquadRide;   // state 1 gathering, 2 driving
static SquadRide g_sride[3][33];
static unsigned char g_sRider[MAX_BOTS];   // this bot is part of its squad's ride (gathering / riding)
static int squad_leader(int team, int sq)
{
    for (int i = 0; i < H->botCount; i++) if (player_team(H->bots[i]) == team && player_squad(H->bots[i]) == sq && player_soldier(H->bots[i]) && !is_pilot_bot(i)) return i;
    return -1;
}
static int mode_goal(int i, const float *from, float *out);
static void squad_vehicle_tick(void)
{
    char nm[40], vn[48];
    for (int team = 1; team <= 2; team++)
        for (int sq = 1; sq <= 32; sq++) {
            SquadRide *r = &g_sride[team][sq];
            if (!r->state) {
                if ((H->frame + team * 33 + sq) % 120) continue;   // a new decision every 2 s per squad
                int L = squad_leader(team, sq), defend = 0, f = squad_objective(team, sq, &defend);
                char *ls = L >= 0 ? player_soldier(H->bots[L]) : NULL; float lp[3], fp[3];
                if (L < 0 || !ls || player_vehicle(H->bots[L]) || DRIVE(L)->enemy || DRIVE(L)->manual || !safe_read(ls + OFF_SOLDIER_POS, lp, 12)) continue;
                // (no flags - Rush / Obliteration / TDM: the leader's mode objective, BF3 bot_objective; the user, 2026-11-05: "the bots should use the
                //  vehicles the same way they did on bf3")
                if (f < 0 || !flag_pos(f, fp)) { f = -1; if (!mode_goal(L, lp, fp)) continue; }
                float trip = sqrtf((fp[0] - lp[0]) * (fp[0] - lp[0]) + (fp[2] - lp[2]) * (fp[2] - lp[2]));
                if (trip < 150.0f) continue;
                float reach = trip > 400.0f ? 120.0f : 50.0f, bd = reach * reach; char *best = NULL;
                int boat = need_boat(lp, fp);   // (BF3: over the water a squad takes a boat - own side or neutral)
                for (int k = 0; k < g_vregN; k++) {
                    char *v = g_vreg[k]; int kind = vehicle_kind(v), vt = vehicle_team(v); float vp[3];
                    if (boat ? (kind != VK_BOAT || (vt && vt != team)) : ((kind != VK_LIGHT && kind != VK_IFV) || vt != team)) continue;
                    if (vehicle_occupied(v) || !vehicle_board_safe(v) || vehicle_boxed_in(v) || !vehicle_pos(v, vp)) continue;
                    int claimed = 0; for (int s2 = 1; s2 <= 32; s2++) if (g_sride[team][s2].veh == v) claimed = 1;
                    float dd = (vp[0] - lp[0]) * (vp[0] - lp[0]) + (vp[2] - lp[2]) * (vp[2] - lp[2]);
                    if (!claimed && dd < bd) { bd = dd; best = v; }
                }
                if (!best) continue;
                r->veh = best; r->driver = L; r->flag = f; r->at = H->frame; r->leaveAt = 0; r->state = 1;
                bot_log("squad: %s squad %d takes a %s for %s%d (%.0f m) - %s drives", team == 1 ? "US" : "RU", sq, vehicle_name(best, vn, sizeof vn), f >= 0 ? "flag #" : "the objective ", f >= 0 ? f : 0, trip, player_name(H->bots[L], nm, sizeof nm));
                continue;
            }
            char *v = r->veh; float vp[3];
            int driverOk = r->driver >= 0 && r->driver < H->botCount && player_soldier(H->bots[r->driver]);
            if (!vehicle_valid(v) || !vehicle_pos(v, vp) || !driverOk || H->frame - r->at > 3 * 60 * 60) {   // gone / driver dead / 3 min
                for (int i = 0; i < H->botCount; i++) if (g_sRider[i] && player_team(H->bots[i]) == team && player_squad(H->bots[i]) == sq) { g_sRider[i] = 0; DRIVE(i)->manual = 0; if (player_vehicle(H->bots[i]) == v) bot_exit_vehicle(i); }
                r->state = 0; r->veh = NULL; continue;
            }
            if (r->state == 1) {   // gathering: walk over, board within 7 m; leave when all in or 15 s after the driver boarded
                int coming = 0, aboard = 0;
                for (int i = 0; i < H->botCount; i++) {
                    if (player_team(H->bots[i]) != team || player_squad(H->bots[i]) != sq || is_pilot_bot(i)) continue;
                    char *so = player_soldier(H->bots[i]); float p[3];
                    if (!so || !safe_read(so + OFF_SOLDIER_POS, p, 12)) continue;
                    if (player_vehicle(H->bots[i]) == v) { aboard++; continue; }
                    float dd = sqrtf((vp[0] - p[0]) * (vp[0] - p[0]) + (vp[2] - p[2]) * (vp[2] - p[2]));
                    if (dd > 200.0f || player_vehicle(H->bots[i]) || DRIVE(i)->enemy) continue;
                    coming++; g_sRider[i] = 1;
                    BotDrive *d = DRIVE(i); d->on = 1; d->manual = 1; d->mode = 1; d->tx = vp[0]; d->tz = vp[2]; d->sprint = dd > 20;
                    if (dd < 7.0f && (i != r->driver ? player_vehicle(H->bots[r->driver]) == v : 1)) {   // the driver first
                        if (bot_board(i, v)) { aboard++; coming--; d->mode = 0; }
                    }
                }
                if (player_vehicle(H->bots[r->driver]) == v && !r->leaveAt) r->leaveAt = H->frame + 15 * 60;
                if (r->leaveAt && (!coming || H->frame > r->leaveAt)) {
                    r->state = 2;
                    bot_log("squad: %s squad %d leaves in its %s with %d aboard - go go go", team == 1 ? "US" : "RU", sq, vehicle_name(v, vn, sizeof vn), aboard);
                    for (int i = 0; i < H->botCount; i++) if (g_sRider[i] && player_team(H->bots[i]) == team && player_squad(H->bots[i]) == sq && player_vehicle(H->bots[i]) != v) { g_sRider[i] = 0; DRIVE(i)->manual = 0; DRIVE(i)->mode = 0; }
                }
                continue;
            }
            // driving: the driver takes it there; SQUAD_DROP short everyone gets out
            float fp[3];
            if (r->flag >= 0 ? !flag_pos(r->flag, fp) : !mode_goal(r->driver, vp, fp)) { r->state = 0; continue; }   // (no flag: the objective, read again - a moving bomb carrier)
            if (player_vehicle(H->bots[r->driver]) != v) { r->state = 0; continue; }
            float gx = fp[0], gz = fp[2], arrive = SQUAD_DROP, w[3];
            if (vehicle_kind(v) == VK_BOAT && boat_landing(vp, fp[0], fp[2], w)) { gx = w[0]; gz = w[2]; arrive = 6.0f; }   // a boat: to its landing
            if (drive_vehicle(r->driver, v, gx, gz, arrive, r->flag)) {
                bot_log("squad: %s squad %d is at flag #%d - everyone out", team == 1 ? "US" : "RU", sq, r->flag);
                for (int i = 0; i < H->botCount; i++) if (player_vehicle(H->bots[i]) == v) { bot_exit_vehicle(i); g_sRider[i] = 0; DRIVE(i)->manual = 0; DRIVE(i)->fwd = DRIVE(i)->turn = 0; }
                r->state = 0; r->veh = NULL;
            }
        }
}

// ---- Stalemate breaking (BF3): a bot fighting within 25 m of one spot for 40 s (not at its flag) breaks off - odd bots flank
// (a spot 30-60 m to the side of the line to the enemy, out of its sight, 25 s leg), even bots push (straight at it for 30 s,
// ignoring all but enemies within 25 m); squad mates stuck in the same fight within 30 m go with it. ----
static float g_smPos[MAX_BOTS][3]; static unsigned g_smSince[MAX_BOTS], g_smUntil[MAX_BOTS]; static unsigned char g_smMode[MAX_BOTS];   // 1 flank, 2 push
static void stalemate_tick(void)
{
    if (H->frame % 30) return;
    char nm[40];
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *so = player_soldier(H->bots[i]); float p[3];
        if (!so || !safe_read(so + OFF_SOLDIER_POS, p, 12) || player_vehicle(H->bots[i])) { g_smSince[i] = 0; g_smMode[i] = 0; continue; }
        if (g_smMode[i]) {   // on a flank / push leg
            if (H->frame > g_smUntil[i]) { g_smMode[i] = 0; d->manual = 0; d->mode = 0; bot_log("stalemate: %s is done %s", player_name(H->bots[i], nm, sizeof nm), g_smMode[i] == 1 ? "flanking" : "pushing"); }
            continue;
        }
        if (!d->enemy || g_hold[i] || d->manual) { g_smSince[i] = 0; continue; }
        if (!g_smSince[i] || (p[0] - g_smPos[i][0]) * (p[0] - g_smPos[i][0]) + (p[2] - g_smPos[i][2]) * (p[2] - g_smPos[i][2]) > 25.0f * 25.0f) { g_smSince[i] = H->frame; memcpy(g_smPos[i], p, 12); continue; }
        if (H->frame - g_smSince[i] < 40 * 60) continue;
        char *es = player_soldier(d->enemy); float ep[3];
        if (!es || !safe_read(es + OFF_SOLDIER_POS, ep, 12)) continue;
        int sq = player_squad(H->bots[i]), team = player_team(H->bots[i]);
        for (int j = 0; j < H->botCount; j++) {   // it and its squad mates in the same stuck fight
            if (j != i && (player_squad(H->bots[j]) != sq || player_team(H->bots[j]) != team || !DRIVE(j)->enemy || g_smMode[j])) continue;
            char *js = player_soldier(H->bots[j]); float jp[3];
            if (!js || !safe_read(js + OFF_SOLDIER_POS, jp, 12) || (jp[0] - p[0]) * (jp[0] - p[0]) + (jp[2] - p[2]) * (jp[2] - p[2]) > 30.0f * 30.0f) continue;
            BotDrive *dj = DRIVE(j);
            int flank = (i & 1) && g_nav && !g_navBuilding;
            float tx = ep[0], tz = ep[2];
            if (flank) {   // a spot 30-60 m to the side, out of the enemy's sight
                float lx = ep[0] - jp[0], lz = ep[2] - jp[2], ll = sqrtf(lx * lx + lz * lz) + 0.01f, sx = -lz / ll, sz = lx / ll, best[3]; int have = 0;
                for (int t = 0; t < 8 && !have; t++) {
                    float side = (t & 1) ? 1.0f : -1.0f, r = 30.0f + (t / 2) * 10.0f, q[3];
                    if (!nav_snap(g_nav, jp[0] + sx * side * r + lx / ll * 10, jp[1], jp[2] + sz * side * r + lz / ll * 10, q)) continue;
                    float e[3] = {ep[0], ep[1] + 1.6f, ep[2]}, b[3] = {q[0], q[1] + 1.2f, q[2]}, h[3], nr[3];
                    if (ray_hit(e, b, h, nr) <= 0) continue;   // seen from the enemy: no flank
                    memcpy(best, q, 12); have = 1;
                }
                if (!have) flank = 0; else { tx = best[0]; tz = best[2]; }
            }
            g_smMode[j] = flank ? 1 : 2; g_smUntil[j] = H->frame + (flank ? 25 : 30) * 60; g_smSince[j] = 0;
            dj->enemy = NULL; dj->aimOn = 0; dj->nact = 0; dj->on = 1; dj->manual = 1; dj->mode = 1; dj->tx = tx; dj->tz = tz; dj->sprint = 1;
            bot_log("stalemate: %s %s after 40 s at one spot", player_name(H->bots[j], nm, sizeof nm), flank ? "flanks" : "pushes");
        }
    }
}

// ---- "hwbp <bot#>" (damage hook research, 2026-11-04): a hardware write breakpoint (DR0, 4 bytes) on that bot's health float
// ([soldier +0x1f0] +0x20) on every thread of the server; a vectored handler logs who wrote it (rip + the exe return addresses on
// the stack) - 12 hits, then all cleared. "hwbp off" clears. The handler is removed at unload (a stale one would crash). ----
static PVOID g_hwVeh; static volatile LONG g_hwHits; static uint64_t g_hwAddr;
static LONG CALLBACK hw_handler(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *cx = ep->ContextRecord;
    cx->Dr6 = 0;
    static float last = 1e9f; float now = g_hwAddr ? *(float *)g_hwAddr : 0;
    if (now >= last - 0.01f) { last = now; return EXCEPTION_CONTINUE_EXECUTION; }   // (regeneration / a reset: not damage)
    last = now;
    LONG n = InterlockedIncrement(&g_hwHits);
    if (n <= 12) {
        char line[400]; int o = snprintf(line, sizeof line, "hwbp #%ld: thread %lu rip +%llx health now %.1f | stack:", n, GetCurrentThreadId(),
                                         (unsigned long long)(cx->Rip - (uint64_t)H->exeBase), g_hwAddr ? *(float *)g_hwAddr : 0.0f);
        uint64_t *sp = (uint64_t *)cx->Rsp; int found = 0;
        for (int k = 0; k < 256 && found < 8 && o < 380; k++) {
            uint64_t v = sp[k];
            if (v >= (uint64_t)H->exeBase + 0x1000 && v < (uint64_t)H->exeBase + 0x1d00000) { o += snprintf(line + o, sizeof line - o, " +%llx", (unsigned long long)(v - (uint64_t)H->exeBase)); found++; }
        }
        bot_log("%s", line);
    }
    if (n >= 12) cx->Dr7 &= ~0xf00ffull;   // (this thread: off; the rest are cleared from the tick)
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void hw_set_all(uint64_t addr)   // addr 0: clear
{
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId(); int nset = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!th) continue;
        int self = te.th32ThreadID == me;
        if (!self) SuspendThread(th);
        CONTEXT cx; memset(&cx, 0, sizeof cx); cx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (self || GetThreadContext(th, &cx)) {
            if (self) { cx.ContextFlags = CONTEXT_DEBUG_REGISTERS; }
            cx.Dr0 = addr; cx.Dr6 = 0;
            cx.Dr7 = addr ? (cx.Dr7 & ~0xf00ffull) | 1ull | (1ull << 16) | (3ull << 18) : (cx.Dr7 & ~0xf00ffull);   // L0, write, 4 bytes
            if (!self && SetThreadContext(th, &cx)) nset++;
        }
        if (!self) ResumeThread(th);
        CloseHandle(th);
    }
    CloseHandle(snap);
    bot_log("hwbp: %s on %d thread(s) ", addr ? "set" : "cleared", nset);
}
static DWORD WINAPI hw_thread(LPVOID p) { hw_set_all((uint64_t)p); return 0; }
static void hw_apply(uint64_t addr) { HANDLE t = CreateThread(NULL, 0, hw_thread, (LPVOID)addr, 0, NULL); if (t) { WaitForSingleObject(t, 3000); CloseHandle(t); } }   // (from another thread: the game thread gets its registers too)
static void hw_off(void) { if (g_hwAddr) { hw_apply(0); g_hwAddr = 0; } if (g_hwVeh) { RemoveVectoredExceptionHandler(g_hwVeh); g_hwVeh = NULL; } }
static void hw_tick(void) { if (g_hwAddr && g_hwHits >= 12) { bot_log("hwbp: 12 hits - off"); hw_apply(0); g_hwAddr = 0; } }
// ---- Supply packs (BF3 pickup_tick): a free bot within 8 m of a friendly ammo box / medkit it needs (hurt; fewer spare rounds
// than it spawned with) walks onto it and stands there a second; 6 s to get there; the same pack not again for 20 s. A pack's
// side: the nearest player within 6 m when it is first seen (its thrower). ----
#define PACK_AMMO 1
#define PACK_HEAL 2
static char *g_pack[MAX_PACKS]; static int g_packTeam[MAX_PACKS], g_packKind[MAX_PACKS], g_packN;
static char *g_pickPack[MAX_BOTS], *g_pickDone[MAX_BOTS][4]; static unsigned g_pickUntil[MAX_BOTS], g_pickStandUntil[MAX_BOTS], g_pickDoneAt[MAX_BOTS][4];
static int g_resMax[MAX_BOTS]; static char *g_resMaxSo[MAX_BOTS];
static int sane_pos(const float *p);
static char *g_repVeh[MAX_BOTS];
static int pack_valid(char *p) { return p && rd64(p) == (uint64_t)EXE(VT_SUPPLY_SPHERE); }
static void packs_update(void)
{
    LONG n = InterlockedExchange(&g_packScanN, -1);
    if (n < 0) return;
    char *keep[MAX_PACKS]; int kt[MAX_PACKS], kk[MAX_PACKS], kn = 0;
    for (int k = 0; k < n && kn < MAX_PACKS; k++) {
        char *p = g_packScan[k]; float pp[3];
        if (!pack_valid(p) || !safe_read(p + 0x140, pp, 12) || !sane_pos(pp) || (pp[0] == 0 && pp[2] == 0)) continue;   // (pooled / dead ones)
        int team = 0, kind = 0;
        for (int j = 0; j < g_packN; j++) if (g_pack[j] == p) { team = g_packTeam[j]; kind = g_packKind[j]; }
        if (!kind) {
            char *as = (char *)rd64(p + 0x108), nm[96] = ""; uint64_t sp = as ? rd64(as + 0x10) : 0;
            if (sp) safe_read((void *)sp, nm, 95);
            nm[95] = 0;
            kind = strstr(nm, "Medic") || strstr(nm, "Medkit") || strstr(nm, "medkit") ? PACK_HEAL : strstr(nm, "Ammo") || strstr(nm, "ammo") ? PACK_AMMO : -1;
            char *pls[128]; int np = all_players(pls, 128); float bd = 6.0f;
            for (int q = 0; q < np; q++) {
                char *so = player_soldier(pls[q]); float sp3[3];
                if (!so || !safe_read(so + OFF_SOLDIER_POS, sp3, 12)) continue;
                float dd = sqrtf((sp3[0] - pp[0]) * (sp3[0] - pp[0]) + (sp3[2] - pp[2]) * (sp3[2] - pp[2]));
                if (dd < bd) { bd = dd; team = player_team(pls[q]); }
            }
            bot_log("packs: %s at (%.0f, %.0f) - %s, team %d", kind == PACK_HEAL ? "a medkit" : kind == PACK_AMMO ? "an ammo box" : "a supply pack", pp[0], pp[2], nm, team);
        }
        keep[kn] = p; kt[kn] = team; kk[kn] = kind; kn++;
    }
    for (int k = 0; k < kn; k++) { g_pack[k] = keep[k]; g_packTeam[k] = kt[k]; g_packKind[k] = kk[k]; }
    g_packN = kn;
}
static int bot_needs(int i, char *pl, char *so, int kind)
{
    if (kind == PACK_HEAL) { float h = soldier_health(so); return h > 0 && h < 99.5f; }
    int mag, res;
    return kind == PACK_AMMO && player_ammo(pl, &mag, &res) && g_resMax[i] > 0 && res < g_resMax[i];
}
static void end_pickup(int i, const char *why)
{
    for (int k = 0; k < 4; k++) if (!g_pickDone[i][k] || H->frame - g_pickDoneAt[i][k] > 20 * 60) { g_pickDone[i][k] = g_pickPack[i]; g_pickDoneAt[i][k] = H->frame; break; }
    char nm[40]; bot_log("packs: %s leaves the pack (%s)", player_name(H->bots[i], nm, sizeof nm), why);
    g_pickPack[i] = NULL; g_pickStandUntil[i] = 0;
    BotDrive *d = DRIVE(i); d->manual = 0; d->mode = 0; g_stopNear[i] = 0;
}
static void pickup_tick(void)
{
    packs_update();
    for (int i = 0; i < H->botCount; i++) {
        char *pl = H->bots[i], *so = player_soldier(pl); BotDrive *d = DRIVE(i); float me[3];
        if (!so || !safe_read(so + OFF_SOLDIER_POS, me, 12)) { g_pickPack[i] = NULL; continue; }
        {   // (the spare it spawned with)
            int mag, res;
            if (g_resMaxSo[i] != so) { g_resMaxSo[i] = so; g_resMax[i] = 0; }
            if (player_ammo(pl, &mag, &res) && res > g_resMax[i]) g_resMax[i] = res;
        }
        int free = !player_vehicle(pl) && !d->enemy && !g_reviving[i] && !g_giveOn[i] && !g_repVeh[i] && !g_rocketVeh[i] && !g_prone[i];
        if (g_pickPack[i]) {
            char *p = g_pickPack[i]; float pp[3];
            if (!free) { g_pickPack[i] = NULL; g_pickStandUntil[i] = 0; continue; }   // something more important came up
            if (!pack_valid(p) || !safe_read(p + 0x140, pp, 12)) { end_pickup(i, "pack gone"); continue; }
            if (H->frame > g_pickUntil[i]) { end_pickup(i, "could not get onto it"); continue; }
            if (g_pickStandUntil[i]) { d->mode = 0; d->fwd = d->strafe = 0; if (H->frame >= g_pickStandUntil[i]) end_pickup(i, "stood on it"); continue; }
            if ((me[0] - pp[0]) * (me[0] - pp[0]) + (me[2] - pp[2]) * (me[2] - pp[2]) < 0.7f * 0.7f) { g_pickStandUntil[i] = H->frame + 60; d->mode = 0; d->fwd = 0; continue; }
            d->on = 1; d->manual = 1; d->mode = 1; d->tx = pp[0]; d->tz = pp[2]; g_stopNear[i] = 0.3f;
            continue;
        }
        if (!free || d->manual || (H->frame + i) % 30) continue;
        char *best = NULL; float bd = 8.0f; int team = player_team(pl);
        for (int k = 0; k < g_packN; k++) {
            char *p = g_pack[k]; float pp[3];
            if (g_packTeam[k] != team || g_packKind[k] <= 0 || !pack_valid(p) || !safe_read(p + 0x140, pp, 12)) continue;
            float dd = sqrtf((me[0] - pp[0]) * (me[0] - pp[0]) + (me[2] - pp[2]) * (me[2] - pp[2]));
            if (dd >= bd || fabsf(pp[1] - me[1]) > 2.5f || !bot_needs(i, pl, so, g_packKind[k])) continue;
            int done = 0;
            for (int m = 0; m < 4; m++) if (g_pickDone[i][m] == p && H->frame - g_pickDoneAt[i][m] < 20 * 60) done = 1;
            float a[3] = {me[0], me[1] + 0.5f, me[2]}, z[3] = {pp[0], pp[1] + 0.5f, pp[2]}, h[3], nr[3];
            if (done || ray_hit(a, z, h, nr) > 0) continue;
            bd = dd; best = p;
        }
        if (!best) continue;
        g_pickPack[i] = best; g_pickUntil[i] = H->frame + 6 * 60; g_pickStandUntil[i] = 0;
        char nm[40];
        bot_log("packs: %s walks onto a friendly supply pack %.1f m away", player_name(pl, nm, sizeof nm), bd);
    }
}
// ---- Entry guard (CRASH 2026-11-04 19:58, exe+0xbd8636 in the player update: [player+0x14e8] - the entry the player is in, beside
// its seat at +0x14e0 - pointed at a freed object (vtable 0), and the update calls its vtable +0x268. The player was a bot (heap
// range of the bot players): a vehicle it sat in was freed without the bot being let out. Every tick: a bot whose entry has no
// vtable in the exe image gets it cleared (the engine skips a NULL one). ----
static void entry_guard_tick(void)
{
    static int shown;
    for (int i = 0; i < H->botCount; i++) {
        char *pl = H->bots[i]; uint64_t e = rd64(pl + 0x14e8), vt = e ? rd64((void *)e) : 0;
        if (!e) continue;
        if (vt >= (uint64_t)H->exeBase && vt < (uint64_t)H->exeBase + 0x3500000) {
            if (shown < 3) { char nm[40]; shown++; bot_log("entry: %s is in %llx (vt+%llx), seat %d", player_name(pl, nm, sizeof nm), (unsigned long long)e, (unsigned long long)(vt - (uint64_t)H->exeBase), (int)rd32(pl + 0x14e0)); }
            continue;
        }
        char nm[40];
        bot_log("entry: %s's entry %llx is gone (vtable %llx) - cleared (it crashed the server 19:58)", player_name(pl, nm, sizeof nm), (unsigned long long)e, (unsigned long long)vt);
        uint64_t zero = 0; DWORD old;
        if (VirtualProtect(pl + 0x14e8, 8, PAGE_READWRITE, &old)) { memcpy(pl + 0x14e8, &zero, 8); VirtualProtect(pl + 0x14e8, 8, old, &old); }
    }
}
// ---- Engineer repairs (BF3): a free bot with a repair tool repairs a damaged (< 95%), stationary friendly vehicle within 25 m it
// can see - or one whose Pilot called "Need repair" within 100 m: walks to 2.5 m from it, faces it, looks ~25 deg down, repair
// tool out, holds the trigger until it is fixed (>= 99%), it drives off, or 60 s. ----
#define REPAIR_RANGE 25.0f
#define REPAIR_CALL_RANGE 100.0f
static char *g_repVeh[MAX_BOTS]; static unsigned g_repAt[MAX_BOTS], g_repUntil[MAX_BOTS], g_repHash[MAX_BOTS], g_repStep[MAX_BOTS];
static int repair_tool_hash(char *pl) { int a = kit_gadget_action(pl, "repairtool"); return a == 14 ? 0x33ebbc17 : a == 13 ? 0x33ebbc16 : 0; }
static void start_repair(int i, char *veh, const char *why)
{
    char nm[40], vn[48];
    g_repVeh[i] = veh; g_repAt[i] = H->frame; g_repUntil[i] = H->frame + 60 * 60; g_repHash[i] = repair_tool_hash(H->bots[i]); g_repStep[i] = 0;
    BotDrive *d = DRIVE(i); d->enemy = NULL; d->nact = 0; d->on = 1; d->manual = 1; g_hold[i] = 0;
    bot_log("repair: %s goes to repair a %s (%.0f%%) - %s", player_name(H->bots[i], nm, sizeof nm), vehicle_name(veh, vn, sizeof vn), vehicle_health_frac(veh) * 100.0f, why);
}
static void end_repair(int i, const char *why)
{
    BotDrive *d = DRIVE(i); char nm[40];
    g_repVeh[i] = NULL; d->manual = 0; d->mode = 0; d->nact = 0; d->aimOn = 0; g_aimPtOn[i] = 0;
    g_inject[i].hash[0] = IN_PRIMARY; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame;
    bot_log("repair: %s stops (%s)", player_name(H->bots[i], nm, sizeof nm), why);
}
static void repair_call_by(char *caller, char *veh)   // "Need repair" (a Pilot's or a human's): the nearest free repairer within 100 m comes
{
    float vp[3]; if (!vehicle_pos(veh, vp)) return;
    int team = player_team(caller), best = -1; float bd = REPAIR_CALL_RANGE;
    for (int j = 0; j < H->botCount; j++) {
        char *so = player_soldier(H->bots[j]); float p[3];
        if (H->bots[j] == caller || !so || player_team(H->bots[j]) != team || player_vehicle(H->bots[j]) || g_repVeh[j] || DRIVE(j)->manual || !repair_tool_hash(H->bots[j]) || !safe_read(so + OFF_SOLDIER_POS, p, 12)) continue;
        float dd = sqrtf((p[0] - vp[0]) * (p[0] - vp[0]) + (p[2] - vp[2]) * (p[2] - vp[2]));
        if (dd < bd) { bd = dd; best = j; }
    }
    char nm[40], vn[48];
    bot_log("repair: %s calls Need repair for its %s (%.0f%%)%s", player_name(caller, nm, sizeof nm), vehicle_name(veh, vn, sizeof vn), vehicle_health_frac(veh) * 100.0f, best < 0 ? " - no engineer near" : "");
    if (best >= 0) start_repair(best, veh, "a Need repair call");
}
static void repair_call(int i, char *veh) { repair_call_by(H->bots[i], veh); }
static void repair_tick(void)
{
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *pl = H->bots[i], *so = player_soldier(pl); float me[3];
        if (!so || player_vehicle(pl) || !safe_read(so + OFF_SOLDIER_POS, me, 12)) { if (g_repVeh[i]) g_repVeh[i] = NULL; continue; }
        if (g_repVeh[i]) {
            char *v = g_repVeh[i]; float vp[3], hf = vehicle_health_frac(v);
            if (!vehicle_valid(v) || !vehicle_pos(v, vp) || hf < 0) { end_repair(i, "vehicle gone"); continue; }
            if (hf >= 0.99f) { end_repair(i, "repaired"); continue; }
            if (H->frame > g_repUntil[i]) { end_repair(i, "60 s"); continue; }
            if (vehicle_speed(v) > 1.0f && g_repStep[i]) { end_repair(i, "it drove off"); continue; }
            float dx = vp[0] - me[0], dz = vp[2] - me[2], dist = sqrtf(dx * dx + dz * dz);
            if (dist > 4.5f) { d->mode = 1; d->tx = vp[0] - dx / (dist + 0.01f) * 3.0f; d->tz = vp[2] - dz / (dist + 0.01f) * 3.0f; g_stopNear[i] = 1.0f; continue; }   // walk to 2.5-3 m off it
            d->mode = 0; d->fwd = d->strafe = 0; g_stopNear[i] = 0;
            d->aimOn = 1; d->aimAt[0] = 0; g_aimPtOn[i] = 1; g_aimPt[i][0] = vp[0]; g_aimPt[i][1] = me[1] + 0.4f; g_aimPt[i][2] = vp[2];   // (~25 deg down at 2.5 m)
            if (g_repStep[i] == 0) { g_inject[i].hash[0] = g_repHash[i]; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->swapAt = H->frame; g_repStep[i] = 1; g_repAt[i] = H->frame; continue; }
            if (H->frame - d->swapAt > 20 && g_inject[i].n && g_inject[i].hash[0] == g_repHash[i]) g_inject[i].n = 0;
            if (H->frame - g_repAt[i] > 50) { d->nact = 1; d->act[0] = ACT_FIRE; }   // the tool is out: hold the trigger
            continue;
        }
        // look for one (once a second): own-side, damaged, standing still, within 25 m and in sight
        if ((H->frame + i) % 60 || d->manual || d->enemy || g_giveOn[i] || g_reviving[i] || !repair_tool_hash(pl)) continue;
        int team = player_team(pl);
        for (int k = 0; k < g_vregN; k++) {
            char *v = g_vreg[k]; float vp[3], hf;
            int vt = vehicle_team(v), kind = vehicle_kind(v);
            if ((vt && vt != team) || kind == VK_STATIC || kind == VK_NONE || vehicle_speed(v) > 0.5f || !vehicle_pos(v, vp)) continue;
            if ((vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2]) > REPAIR_RANGE * REPAIR_RANGE) continue;
            if ((hf = vehicle_health_frac(v)) < 0 || hf >= 0.95f) continue;
            if (vehicle_enemy_driver(v, team)) continue;
            int taken = 0; for (int j = 0; j < H->botCount; j++) if (g_repVeh[j] == v) taken = 1;
            float e[3] = {me[0], me[1] + 1.6f, me[2]}, c[3] = {vp[0], vp[1] + 1.0f, vp[2]};
            if (taken || !can_see(e, c, sqrtf((vp[0] - me[0]) * (vp[0] - me[0]) + (vp[2] - me[2]) * (vp[2] - me[2])))) continue;
            start_repair(i, v, "it is damaged");
            break;
        }
    }
}

// ---- Objective brain (BF3 style): each free bot walks a route to the nearest flag its team does not own, holds it until
// it is ours, then the next. Flag: position +0x140, owner team +0x118 (verified 2026-11-04: 0 -> 1 when the user's team took it;
// +0x114 = the capturing team?). Bots busy with an order (give job, follow, manual move) are left alone. ----
#define OFF_FLAG_POS   0x140
#define OFF_FLAG_OWNER 0x118
static int g_brain = 1;
static int sane_pos(const float *p) { return isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]) && fabsf(p[0]) < 20000.0f && fabsf(p[1]) < 20000.0f && fabsf(p[2]) < 20000.0f; }
static int flag_pos(int k, float *p) { return k >= 0 && k < g_flagN && rd64(g_flag[k]) == (uint64_t)EXE(0x01d71ba0) && safe_read(g_flag[k] + OFF_FLAG_POS, p, 12) && (p[0] != 0 || p[2] != 0) && sane_pos(p); }   // (a live capture point only: Siege's freed ones stayed in the list on Titan, 22:25)
// +0x118 turns to a team as soon as it starts capturing (bots walked in, saw "ours", left, it reset - 2026-11-04); the flag is
// only ours when +0x118, +0x11c and +0x120 all say so (all three went 0 -> 1 on the user's full capture).
static int flag_ours(int k, int team)
{
    return (int)rd32(g_flag[k] + 0x118) == team && (int)rd32(g_flag[k] + 0x11c) == team && (int)rd32(g_flag[k] + 0x120) == team;
}
// ---- Squads (BF3 squad_join / allocate_squads) ----
// A bot with no squad joins a bot squad of its team with room (BF4 squads hold 5), else a new one (squads 1..32); Pilots
// stay out of squads (they drive their own). Squad = player +0x2508 (VERIFIED: followed set_squad 2 -> 3); joining =
// 0x249970 (admin.movePlayer's squad step) - works while alive. Every 30 s or when flag ownership / the bot squads change:
// each flag the team does not own gets its ATTACKERS_PER_FLAG closest bot squads; the rest defend our flags, the one
// nearest the enemy first; with no flag of ours left the rest attack too (the two nearest, alternating).
#define OFF_PLAYER_SQUAD 0x2508
static int set_squad(char *pl, int squad);
#define SQUAD_SIZE 5
#define ATTACKERS_PER_FLAG 2
#define SQUAD_ALLOC_REFRESH (30 * 60)
static int player_squad(char *pl) { return (int)rd32(pl + OFF_PLAYER_SQUAD); }
static int is_pilot_bot(int i) { char nm[40]; return strstr(player_name(H->bots[i], nm, sizeof nm), "Pilot") != NULL; }
static signed char g_squadTarget[3][33];   // flag index + 1 per team / squad (0 = none)
static unsigned char g_squadDefend[3][33];
static unsigned g_allocAt[3], g_allocSig[3];
static int g_brain;
static void squad_join_tick(void)
{
    if (!g_brain) return;   // ("brain off": test bots keep the squads set by hand)
    if (H->frame % 15) return;   // up to 4 moves, 4 x a second
    char *pl[128]; int n = all_players(pl, 128), moves = 0;
    for (int team = 1; team <= 2 && moves < 4; team++) {
        // set N -> the N-th squad (1..32) with no human in it
        int human[33] = {0}, setSquad[40] = {0};
        for (int q = 0; q < n; q++) { int s2 = player_squad(pl[q]); if (player_team(pl[q]) == team && s2 >= 1 && s2 <= 32 && bot_index(pl[q]) < 0) human[s2]++; }
        for (int s2 = 1, set = 1; s2 <= 32 && set < 40; s2++) if (!human[s2]) setSquad[set++] = s2;
        for (int pass = 0; pass < 2 && moves < 4; pass++)   // pass 0: out of a squad that belongs to another set; pass 1: into its own
            for (int i = 0; i < H->botCount && moves < 4; i++) {
                if (player_team(H->bots[i]) != team) continue;
                char nm[40]; int t2, k = roster_ordinal(player_name(H->bots[i], nm, sizeof nm), &t2);
                if (k < 0 || k >= 1000) continue;
                int set = roster_set(k), want = set < 40 ? setSquad[set] : 0, sq = player_squad(H->bots[i]);
                if (!want || sq == want) continue;
                if (pass == 0) {
                    int owner = 0;   // the set whose squad this bot sits in
                    for (int q = 1; q < 40; q++) if (setSquad[q] == sq) owner = q;
                    if (sq > 0 && owner && owner != set) { set_squad(H->bots[i], 0); moves++; bot_log("squad: %s leaves %s squad %d (set %d's)", nm, team == 1 ? "US" : "RU", sq, owner); }
                } else {
                    int cnt = 0;
                    for (int q = 0; q < n; q++) if (player_team(pl[q]) == team && player_squad(pl[q]) == want) cnt++;
                    if (cnt >= SQUAD_SIZE) continue;
                    int ok = set_squad(H->bots[i], want); moves++;
                    bot_log("squad: %s joins %s squad %d%s", nm, team == 1 ? "US" : "RU", want, ok ? "" : " (FAILED)");
                }
            }
    }
}
static void squad_centre(int team, int squad, float *ref)
{
    int n = 0; ref[0] = ref[2] = 0;
    for (int i = 0; i < H->botCount; i++) {
        char *so = player_soldier(H->bots[i]); float p[3];
        if (!so || player_team(H->bots[i]) != team || player_squad(H->bots[i]) != squad || !safe_read(so + OFF_SOLDIER_POS, p, 12)) continue;
        ref[0] += p[0]; ref[2] += p[2]; n++;
    }
    if (n) { ref[0] /= n; ref[2] /= n; }
}
static float d2xz(const float *a, const float *b) { float dx = a[0] - b[0], dz = a[2] - b[2]; return dx * dx + dz * dz; }
static void allocate_squads(int team)
{
    int sq[32], ns = 0;
    float cen[32][3], teamCen[3] = {0, 0, 0}, enemy[3] = {0, 0, 0};
    unsigned mask = 0;
    for (int i = 0; i < H->botCount; i++) { int s2 = player_squad(H->bots[i]); if (player_team(H->bots[i]) == team && s2 >= 1 && s2 <= 31) mask |= 1u << s2; }
    for (int s2 = 1; s2 <= 31; s2++) if (mask & (1u << s2)) { squad_centre(team, s2, cen[ns]); teamCen[0] += cen[ns][0]; teamCen[2] += cen[ns][2]; sq[ns++] = s2; }
    if (!ns) return;
    teamCen[0] /= ns; teamCen[2] /= ns;
    {   int ne = 0;   // the enemy's centre (BF3 used their HQ)
        for (int i = 0; i < H->botCount; i++) { char *so = player_soldier(H->bots[i]); float p[3];
            if (so && player_team(H->bots[i]) == 3 - team && safe_read(so + OFF_SOLDIER_POS, p, 12)) { enemy[0] += p[0]; enemy[2] += p[2]; ne++; } }
        if (ne) { enemy[0] /= ne; enemy[2] /= ne; } }
    int att[16], na = 0, def[16], nd = 0;
    float fp[3], fq[3];
    for (int f = 0; f < g_flagN && f < 16; f++) {
        if (!flag_pos(f, fp)) continue;
        if (!flag_ours(f, team)) { int k = na++; while (k > 0 && (flag_pos(att[k - 1], fq), d2xz(fq, teamCen) > d2xz(fp, teamCen))) { att[k] = att[k - 1]; k--; } att[k] = f; }
        else { int k = nd++; while (k > 0 && (flag_pos(def[k - 1], fq), d2xz(fq, enemy) > d2xz(fp, enemy))) { def[k] = def[k - 1]; k--; } def[k] = f; }
    }
    int target[32], defend[32];
    for (int k = 0; k < ns; k++) { target[k] = -1; defend[k] = 0; }
    for (int a = 0; a < na; a++) {   // the closest free squads to each flag to take
        flag_pos(att[a], fp);
        for (int n2 = 0; n2 < ATTACKERS_PER_FLAG; n2++) {
            int best = -1;
            for (int k = 0; k < ns; k++) if (target[k] < 0 && (best < 0 || d2xz(cen[k], fp) < d2xz(cen[best], fp))) best = k;
            if (best < 0) break;
            target[best] = att[a]; defend[best] = 0;
        }
    }
    for (int k = 0, r = 0; k < ns; k++) {   // the rest: hold our flags, front line first
        if (target[k] >= 0) continue;
        if (nd) { target[k] = def[r % nd]; defend[k] = 1; }
        else if (na) { target[k] = att[(r % 2 == 0 || na < 2) ? 0 : 1]; defend[k] = 0; }
        r++;
    }
    for (int k = 0; k < ns; k++) {
        int s2 = sq[k];
        if (g_squadTarget[team][s2] - 1 != target[k] || g_squadDefend[team][s2] != defend[k])
            bot_log("squad: %s squad %d -> %s flag %d", team == 1 ? "US" : "RU", s2, target[k] < 0 ? "none" : defend[k] ? "defend" : "attack", target[k]);
        g_squadTarget[team][s2] = (signed char)(target[k] + 1);
        g_squadDefend[team][s2] = (unsigned char)defend[k];
    }
}
static int squad_objective(int team, int squad, int *defend)
{
    if (team < 1 || team > 2 || squad < 1 || squad > 31 || !g_flagN) return -1;
    if (H->frame % 15 == 0 || !g_allocAt[team]) {
        unsigned sig = 0;
        for (int i = 0; i < H->botCount; i++) if (player_team(H->bots[i]) == team) sig = sig * 33u + (unsigned)player_squad(H->bots[i]);
        for (int f = 0; f < g_flagN; f++) sig = sig * 31u + (unsigned)flag_ours(f, team);
        if (sig != g_allocSig[team] || H->frame - g_allocAt[team] > SQUAD_ALLOC_REFRESH || !g_allocAt[team]) {
            g_allocSig[team] = sig; g_allocAt[team] = H->frame ? H->frame : 1;
            allocate_squads(team);
        }
    }
    int t = g_squadTarget[team][squad] - 1;
    if (defend) *defend = g_squadDefend[team][squad];
    return t >= 0 && t < g_flagN ? t : -1;
}

// ---- At the flag (BF3): each bot going to a flag takes its own sector of the ring round it (attack 5-9 m, defend up to
// 14 m), a spot with something solid between it and the outside if it can find one (a ray from 35 m out to its body hits
// within 2.5 m of it), faces outward and crouches there; a guard stands 20-30 s, then patrols to another spot. ----
#define SECTOR_ATTACK_MIN 5.0f
#define SECTOR_ATTACK_MAX 9.0f
#define SECTOR_DEFEND_MAX 14.0f
static int g_secFlag[MAX_BOTS] = {[0 ... MAX_BOTS - 1] = -1};
static int g_secDefend[MAX_BOTS];
static float g_secPos[MAX_BOTS][3], g_secYaw[MAX_BOTS];
static unsigned g_secUntil[MAX_BOTS];
static unsigned char g_hold[MAX_BOTS];
static int flag_sector_spot(int i, int f, int defend, float *out, float *yawOut)
{
    float fp[3];
    if (!g_nav || g_navBuilding || !flag_pos(f, fp)) return 0;
    int team = player_team(H->bots[i]), n = 0, rank = 0;
    for (int j = 0; j < H->botCount; j++) {
        if (player_team(H->bots[j]) != team || !player_soldier(H->bots[j])) continue;
        if (j != i && g_secFlag[j] != f) continue;
        n++;
        if (j < i) rank++;
    }
    if (n < 1) n = 1;
    float ang0 = f * 1.3f + 6.2831853f * rank / n, rmax = defend ? SECTOR_DEFEND_MAX : SECTOR_ATTACK_MAX, half = 3.14159265f / n;
    if (half > 0.6f) half = 0.6f;
    float best[3] = {0}, bestYaw = 0; int have = 0;
    for (int t = 0; t < 12; t++) {
        float ang = ang0 + (defend ? ((rand() % 200) - 100) / 100.0f * half : ((t % 3) - 1) * half * 0.6f);
        float r = SECTOR_ATTACK_MIN + (rmax - SECTOR_ATTACK_MIN) * ((t / 3) / 3.0f + (defend ? (rand() % 100) / 300.0f : 0));
        float dx = sinf(ang), dz = cosf(ang), pt[3];
        if (!nav_snap(g_nav, fp[0] + dx * r, fp[1], fp[2] + dz * r, pt) || fabsf(pt[1] - fp[1]) > 2.5f) continue;   // (on the flag's floor)
        float threat[3] = {fp[0] + dx * (r + 35.0f), pt[1] + 1.6f, fp[2] + dz * (r + 35.0f)}, body[3] = {pt[0], pt[1] + 0.9f, pt[2]}, hit[3], nr[3];
        int cover = ray_hit(threat, body, hit, nr) > 0 && (hit[0] - pt[0]) * (hit[0] - pt[0]) + (hit[2] - pt[2]) * (hit[2] - pt[2]) < 2.5f * 2.5f;
        if (!have || cover) { memcpy(best, pt, 12); bestYaw = atan2f(dx, dz); have = 1; }
        if (cover) break;
    }
    if (!have) return 0;
    memcpy(out, best, 12); *yawOut = bestYaw;
    return 1;
}

static int g_localFlag[MAX_BOTS];
// ---- Recon perches (BF3 flag perch survey + recon overwatch): per flag up to 16 perches - walkable ground 4-25 m above the
// flag's floor within 60 m, the flag in view, 8 m apart - found once per grid from 400 candidates; a squad's Recon going to
// its flag climbs to one (6 m from another Recon's), stands there facing the flag, and after 30 s with no contact takes
// another. ----
#define PERCH_MAX 16
static float g_perch[16][PERCH_MAX][3]; static int g_perchN[16]; static unsigned g_perchFor[16];
static int g_perchK[MAX_BOTS] = {[0 ... MAX_BOTS - 1] = -1};   // (declared again here with its initial value)
static int g_perchFlag[MAX_BOTS]; static unsigned g_perchQuiet[MAX_BOTS];
static void perch_survey(int f)
{
    float fp[3];
    if (f < 0 || f >= 16 || !g_nav || g_navBuilding || g_perchFor[f] == g_nav->serial || !flag_pos(f, fp)) return;
    g_perchFor[f] = g_nav->serial; g_perchN[f] = 0;
    unsigned seed = 12345u + f * 7919u;
    for (int t = 0; t < 400 && g_perchN[f] < PERCH_MAX; t++) {
        seed = seed * 1103515245u + 12345u; float a = (seed >> 8) % 6283 / 1000.0f;
        seed = seed * 1103515245u + 12345u; float r = 8.0f + (seed >> 8) % 52;
        seed = seed * 1103515245u + 12345u; float up = 6.0f + (seed >> 8) % 18;
        float p[3];
        if (!nav_snap(g_nav, fp[0] + r * sinf(a), fp[1] + up, fp[2] + r * cosf(a), p)) continue;
        if (p[1] < fp[1] + 4.0f || p[1] > fp[1] + 25.0f) continue;
        int near2 = 0; for (int k = 0; k < g_perchN[f]; k++) if ((g_perch[f][k][0] - p[0]) * (g_perch[f][k][0] - p[0]) + (g_perch[f][k][2] - p[2]) * (g_perch[f][k][2] - p[2]) < 64.0f) near2 = 1;
        if (near2) continue;
        float e[3] = {p[0], p[1] + 1.6f, p[2]}, fc[3] = {fp[0], fp[1] + 1.0f, fp[2]};
        if (!can_see(e, fc, sqrtf((fp[0] - p[0]) * (fp[0] - p[0]) + (fp[1] - p[1]) * (fp[1] - p[1]) + (fp[2] - p[2]) * (fp[2] - p[2])))) continue;
        memcpy(g_perch[f][g_perchN[f]++], p, 12);
    }
    bot_log("perch: flag #%d - %d recon perch(es) found", f, g_perchN[f]);
}
static int perch_pick(int i, int f, int skip)
{
    perch_survey(f);
    if (f < 0 || f >= 16) return -1;
    for (int t = 0; t < g_perchN[f]; t++) {
        int k = (skip + 1 + t + i) % g_perchN[f];
        int taken = 0;
        for (int j = 0; j < H->botCount; j++) if (j != i && g_perchFlag[j] == f && g_perchK[j] >= 0) {
            float *q = g_perch[f][g_perchK[j]], *p = g_perch[f][k];
            if ((q[0] - p[0]) * (q[0] - p[0]) + (q[2] - p[2]) * (q[2] - p[2]) < 36.0f) taken = 1; }
        if (!taken && k != skip) return k;
    }
    return -1;
}

// ---- Rush (BF3 rush_scan / rush_assign_ops / rush_brain_tick, BF4 objects): the M-COMs' state from their interaction pairs; each
// one that needs its panel worked gets an operator - the nearest bot of that side on foot (attackers arm, defenders defuse an
// armed one), kept until it dies / leaves or one twice as close comes; it walks up, faces the M-COM and holds interact (the fight
// waits); 12 s with nothing: another side of it. Everyone else holds a spot 6-14 m round its squad's M-COM (defenders near an
// armed one go to it). The attackers: the side that spawned further from the live M-COMs. ----
#define MAX_MCOM 16
static int g_mcomN, g_rushAtt; static float g_mcomPos[MAX_MCOM][3], g_mcomFwd[MAX_MCOM][3];   // (MAX_MCOM 16: declared early for navbuild too)
static char *g_mcomEnt[MAX_MCOM][2], *g_mcomCrate[MAX_MCOM]; static unsigned g_mcomArmedUntil[MAX_MCOM]; static unsigned char g_mcomState[MAX_MCOM], g_mcomSeen[MAX_MCOM]; static int g_mcomOp[MAX_MCOM];
static unsigned g_mcomOpAt[MAX_MCOM], g_mcomHoldAt[MAX_MCOM]; static unsigned char g_mcomSide[MAX_MCOM];
static int is_rush_mode(void) { char m[48] = ""; chat_game_mode(m, sizeof m); return strstr(m, "Rush") != NULL; }
static int rush_live(int *out) { int n = 0; for (int k = 0; k < g_mcomN; k++) if (g_mcomState[k] <= 1) out[n++] = k; return n; }
static int is_obl_mode(void);
static float g_bombPos[3]; static int g_bombOk;   // (Obliteration: where the bomb is; 1 tracked, 2 its model on the ground)
static void rush_scan(void)
{
    LONG ni = InterlockedExchange(&g_intScanN, -1), nc = InterlockedExchange(&g_crateScanN, -1);
    if (ni < 0 || nc < 0) return;
    if (g_rushLevel != current_level()) { g_rushLevel = current_level(); g_mcomN = 0; g_rushAtt = 0; }
    char *cr[MAX_RUSH_OBJ]; int ncr = 0;
    for (int k = 0; k < nc; k++) if (rd64(g_crateScan[k]) == (uint64_t)EXE(VT_STATIC_MODEL)) cr[ncr++] = g_crateScan[k];
    // M-COMs: crates within 4 m of each other
    int n = 0; float pos[MAX_MCOM][3], fwd[MAX_MCOM][3]; char *first[MAX_MCOM];
    for (int k = 0; k < ncr; k++) {
        float m[16]; if (!safe_read(cr[k] + 0x1b0, m, 64) || !sane_pos(m + 12) || (m[12] == 0 && m[14] == 0)) continue;
        int q = 0; for (; q < n; q++) if ((pos[q][0] - m[12]) * (pos[q][0] - m[12]) + (pos[q][2] - m[14]) * (pos[q][2] - m[14]) < 16.0f) break;
        if (q < n) { if (cr[k] < first[q]) first[q] = cr[k]; continue; }
        if (n >= MAX_MCOM) continue;
        memcpy(pos[n], m + 12, 12); memcpy(fwd[n], m + 8, 12); first[n] = cr[k]; n++;
    }
    // arm / defuse pairs
    char *ia[MAX_RUSH_OBJ]; int nia = 0;
    for (int k = 0; k < ni; k++) {
        char *o = g_intScan[k]; float l[3]; char *d = rd64(o) == (uint64_t)EXE(VT_INTERACTION) ? (char *)rd64(o + 0x30) : NULL;
        if (d && safe_read(d + 0x50, l, 12) && ((fabsf(l[0]) < 0.05f && fabsf(l[1] - 1.2f) < 0.05f && fabsf(l[2] + 0.22f) < 0.05f) ||   // (Rush's M-COM panel)
                                                (fabsf(l[0] - 0.04f) < 0.05f && fabsf(l[1] - 1.26f) < 0.05f && fabsf(l[2] - 0.81f) < 0.05f))) ia[nia++] = o;   // (an Obliteration
            // target - Hangar 21 2026-11-05: plant hold 2.0 s, defuse 3.0 s, the pair 0x580 apart; no pair matched, nothing was ever live)
    }
    for (int a = 0; a < nia; a++) for (int b = a + 1; b < nia; b++) if (ia[b] < ia[a]) { char *t = ia[a]; ia[a] = ia[b]; ia[b] = t; }
    { static int shown; if (shown++ < 3) { bot_log("rush: scan - %ld interaction(s), %ld crate(s) -> %d M-COM cluster(s), %d M-COM interaction(s)", ni, nc, n, nia);
        for (int z = 0; z < n; z++) bot_log("rush:   M-COM cluster %d at (%.0f %.0f %.0f) first crate %p", z, pos[z][0], pos[z][1], pos[z][2], first[z]);
        for (int z = 0; z < nia; z++) bot_log("rush:   int %p +14 %08x +d8 %08x", ia[z], rd32(ia[z] + 0x14), rd32(ia[z] + 0xd8)); } }
    if (n != g_mcomN) { g_mcomN = n; for (int k = 0; k < n; k++) { g_mcomEnt[k][0] = g_mcomEnt[k][1] = NULL; g_mcomSeen[k] = 0; g_mcomState[k] = 3; g_mcomOp[k] = -1; } bot_log("rush: %d M-COM(s) on this level", n); }
    for (int k = 0; k < n; k++) { g_mcomCrate[k] = first[k]; memcpy(g_mcomPos[k], pos[k], 12); float fl = sqrtf(fwd[k][0] * fwd[k][0] + fwd[k][2] * fwd[k][2]) + 1e-6f; g_mcomFwd[k][0] = fwd[k][0] / fl; g_mcomFwd[k][1] = 0; g_mcomFwd[k][2] = fwd[k][2] / fl; }
    for (int a = 0; a + 1 < nia; a++) {
        {   // a pair: arm (the shorter hold, data +0x90) then defuse, close together (Rush 0x210 apart, Obliteration 0x580)
            float ha = 0, hd = 0; char *da = (char *)rd64(ia[a] + 0x30), *dd = (char *)rd64(ia[a + 1] + 0x30);
            if (!da || !dd || !safe_read(da + 0x90, &ha, 4) || !safe_read(dd + 0x90, &hd, 4) || ia[a + 1] - ia[a] > 0x1000 || !(ha < hd)) continue;
        }
        int best = -1; for (int k = 0; k < n; k++) if (first[k] > ia[a] && (best < 0 || first[k] < first[best])) best = k;   // (allocated right after it)
        if (best >= 0) { g_mcomEnt[best][0] = ia[a]; g_mcomEnt[best][1] = ia[a + 1]; }
        a++;
    }
}
// State (2026-11-05: no live / armed flag found in the BF4 objects): destroyed = its crates are gone (the static model freed); live =
// the nearest not-destroyed pair to the attackers' side; armed = an attacker held interact at it 8 s (the M-COM data's 8.0) - for 45 s.
static int is_obl_mode(void);
static void rush_release(int k, const char *why);
static float g_rushAttC[2]; static int g_rushAttCOk;
static void rush_update(void)
{
    if (g_rushLevel != current_level()) {   // (a new level: the old one's crates are being freed - not "destroyed")
        for (int k = 0; k < g_mcomN; k++) if (g_mcomOp[k] >= 0) rush_release(k, "new level");
        g_rushLevel = current_level(); g_mcomN = 0; g_rushAtt = 0; return;
    }
    // State (VERIFIED 2026-11-05 10:52 on Golmud - a bot armed M-COM 1, it blew 30 s later): each half's +0xd8 low 3 bits are 7 while
    // that half can be used, 4 when not (the upper bits vary): arm 7 = live (to arm), defuse 7 = ARMED; destroyed = flags (+0x18)
    // 0x10000 clear (arm 0 / defuse 3). The arm half's +0xd0 float is the hold timer (0 -> ~2.5 s while interact is held). (0x8000 in
    // the flags is NOT live: it is set while a soldier is near.)
    int alive[MAX_MCOM], na = 0;
    for (int k = 0; k < g_mcomN; k++) {
        char *ea = g_mcomEnt[k][0], *ed = g_mcomEnt[k][1];
        int okA = ea && rd64(ea) == (uint64_t)EXE(VT_INTERACTION), okD = ed && rd64(ed) == (uint64_t)EXE(VT_INTERACTION);
        uint32_t fl = okA ? rd32(ea + 0x18) : 0;
        int st = !fl ? 3 : !(fl & 0x10000) ? 2 : okD && (rd32(ed + 0xd8) & 7) == 7 ? 1 : (rd32(ea + 0xd8) & 7) == 7 ? 0 : 3;
        if (is_obl_mode()) {   // Obliteration (Hangar 21 12:18): the plant half's flags always read "gone" and its usable bits 0 (only the bomb carrier can
            // plant); the defuse half shows the target: 0x10000 set = there (003d121f), its usable bits 7 = ARMED. The 6 parked copies off
            // the map read gone on both halves.
            uint32_t fd = okD ? rd32(ed + 0x18) : 0;
            st = !(fl | fd) ? 3 : !((fl | fd) & 0x10000) ? 2 : 0;
            if (st == 0 && g_bombOk == 2 && (g_bombPos[0] - g_mcomPos[k][0]) * (g_bombPos[0] - g_mcomPos[k][0]) + (g_bombPos[2] - g_mcomPos[k][2]) * (g_bombPos[2] - g_mcomPos[k][2]) < 4.0f * 4.0f)
                st = 1;   // ARMED: the bomb's model lies on it (VERIFIED with the user's plant at M4, Hangar 21 12:31; destroyed: both halves lose 0x10000)
            // (the plant half - 2.0 s - is switched on
            //  (flags bit 0x10) only at the targets the bomb carrier's team may attack: Hangar 21 12:31, team 1 carrying -> on at the 3 southern ones)
        }
        if (st != g_mcomState[k]) {
            static const char *const kSt[] = {"live (to arm)", "ARMED", "destroyed", "not live yet"};
            if (st == 1 && g_mcomState[k] == 0 && is_rush_mode()) {   // (BF3 rush_crate_event: who armed it attacks - the soldier nearest it now)
                char *pls[128]; int np = all_players(pls, 128), bt = 0; float bd = 6.0f * 6.0f;
                for (int q = 0; q < np; q++) { char *so = player_soldier(pls[q]); float p[3]; int t = player_team(pls[q]);
                    if (!so || (t != 1 && t != 2) || !safe_read(so + OFF_SOLDIER_POS, p, 12)) continue;
                    float dd = (p[0] - g_mcomPos[k][0]) * (p[0] - g_mcomPos[k][0]) + (p[2] - g_mcomPos[k][2]) * (p[2] - g_mcomPos[k][2]);
                    if (dd < bd) { bd = dd; bt = t; } }
                if (bt && bt != g_rushAtt) { bot_log("rush: M-COM %d armed by team %d - they attack (was %d)", k, bt, g_rushAtt); g_rushAtt = bt; g_rushAttCOk = 0; }
            }
            bot_log("rush: M-COM %d at (%.0f, %.0f) is %s (flags %08x)", k, g_mcomPos[k][0], g_mcomPos[k][2], kSt[st], fl);
            g_mcomState[k] = (unsigned char)st;
        }
        if (st != 2) alive[na++] = k;
    }
    if (g_rushAtt) {   // the attackers' centre (the defenders guard that side)
        double sx = 0, sz = 0; int c = 0; char *pls[128]; int np = all_players(pls, 128);
        for (int q = 0; q < np; q++) { char *so = player_team(pls[q]) == g_rushAtt ? player_soldier(pls[q]) : NULL; float p[3];
            if (so && safe_read(so + OFF_SOLDIER_POS, p, 12) && sane_pos(p)) { sx += p[0]; sz += p[2]; c++; } }
        if (c) { g_rushAttC[0] = (float)(sx / c); g_rushAttC[1] = (float)(sz / c); g_rushAttCOk = 1; }
    }
    if (!na || !is_rush_mode()) return;
    {   // the attackers (once a level, an arm corrects it): the side that SPAWNS further from the M-COMs left - each new soldier's first
        // position (its spawn), not where everyone is now (Paracel 11:21: the human attacker was already on the carrier - "team 2 attacks")
        static char *lastSo[128]; static char *lastPl[128]; static double sum[3]; static int cnt[3]; static uint64_t forLvl;
        if (forLvl != g_rushLevel) { forLvl = g_rushLevel; memset(lastSo, 0, sizeof lastSo); memset(lastPl, 0, sizeof lastPl); sum[1] = sum[2] = 0; cnt[1] = cnt[2] = 0; }
        char *pls[128]; int np = all_players(pls, 128);
        for (int q = 0; q < np && q < 128; q++) { int t = player_team(pls[q]); char *so = player_soldier(pls[q]); float p[3];
            if (lastPl[q] != pls[q]) { lastPl[q] = pls[q]; lastSo[q] = so; continue; }   // (a slot taken over: its current soldier is no spawn)
            if (!so || so == lastSo[q]) { if (!so) lastSo[q] = NULL; continue; }
            lastSo[q] = so;
            if ((t != 1 && t != 2) || !safe_read(so + OFF_SOLDIER_POS, p, 12) || !sane_pos(p)) continue;
            float bd = 1e30f; for (int z = 0; z < na; z++) { float *m = g_mcomPos[alive[z]]; float dd = (m[0] - p[0]) * (m[0] - p[0]) + (m[2] - p[2]) * (m[2] - p[2]); if (dd < bd) bd = dd; }
            sum[t] += sqrtf(bd); cnt[t]++; }
        if (!g_rushAtt && cnt[1] >= 1 && cnt[2] >= 1) { g_rushAttCOk = 0; g_rushAtt = sum[1] / cnt[1] > sum[2] / cnt[2] ? 1 : 2;
            bot_log("rush: team %d attacks (spawns a mean %.0f m vs %.0f m from the M-COMs)", g_rushAtt, sum[g_rushAtt] / cnt[g_rushAtt], sum[3 - g_rushAtt] / cnt[3 - g_rushAtt]); }
    }
}
static void rush_release(int k, const char *why)
{
    int i = g_mcomOp[k];
    if (i < 0 || i >= H->botCount) { g_mcomOp[k] = -1; return; }
    BotDrive *d = DRIVE(i); char nm[40];
    d->manual = 0; d->mode = 0; d->fwd = 0; d->aimOn = 0; g_aimPtOn[i] = 0; g_stopNear[i] = 0; g_driveTy[i] = NAN; g_directGoal[i] = 0;
    if (g_inject[i].n && g_inject[i].hash[0] == IN_INTERACT) g_inject[i].n = 0;
    bot_log("rush: %s leaves M-COM %d's panel (%s)", player_name(H->bots[i], nm, sizeof nm), k, why);
    g_mcomOp[k] = -1; g_mcomHoldAt[k] = 0;
}
static int rush_is_op(int i) { for (int k = 0; k < g_mcomN; k++) if (g_mcomOp[k] == i) return 1; return 0; }
static int is_obl_mode(void);
static void obl_update(void);
static int obl_need(int k, int *onlyBot);
static void rush_tick(void)
{
    int obl = is_obl_mode();
    if ((!is_rush_mode() && !obl) || !g_brain) return;   // ("brain off": test bots left alone)
    if (H->frame % 60 == 11) { rush_scan(); rush_update(); if (obl) obl_update(); }
    if (!g_mcomN || (!g_rushAtt && !obl)) return;
    for (int k = 0; k < g_mcomN; k++) {
        int onlyBot = -1;
        int need = obl ? obl_need(k, &onlyBot) : g_mcomState[k] == 0 ? g_rushAtt : g_mcomState[k] == 1 ? 3 - g_rushAtt : 0;   // (BF3: attackers arm a live one, defenders defuse an armed one)
        int cur = g_mcomOp[k];
        if (cur >= 0 && (!need || cur >= H->botCount || !player_soldier(H->bots[cur]) || player_team(H->bots[cur]) != need || player_vehicle(H->bots[cur]))) { rush_release(k, !need ? "done" : "lost"); cur = -1; }
        if (!need) continue;
        float *mp = g_mcomPos[k];
        if (H->frame % 60 == 23) {   // the nearest bot of that side on foot (kept unless one twice as close)
            int bi = cur; float bd = 1e30f;
            if (cur >= 0) { char *cs = player_soldier(H->bots[cur]); float p[3]; if (cs && safe_read(cs + OFF_SOLDIER_POS, p, 12)) bd = ((p[0] - mp[0]) * (p[0] - mp[0]) + (p[2] - mp[2]) * (p[2] - mp[2])) * 0.25f; }
            for (int j = 0; j < H->botCount; j++) {
                char *js = player_soldier(H->bots[j]); float p[3];
                if (!js || player_team(H->bots[j]) != need || (onlyBot >= 0 && j != onlyBot) || player_vehicle(H->bots[j]) || is_pilot_bot(j) || g_reviving[j] || (j != cur && rush_is_op(j)) || !safe_read(js + OFF_SOLDIER_POS, p, 12)) continue;
                float dd = (p[0] - mp[0]) * (p[0] - mp[0]) + (p[2] - mp[2]) * (p[2] - mp[2]);
                if (dd < bd) { bd = dd; bi = j; }
            }
            if (bi != cur) { if (cur >= 0) rush_release(k, "a nearer one"); g_mcomOp[k] = bi; g_mcomOpAt[k] = H->frame; g_mcomHoldAt[k] = 0; g_mcomSide[k] = 0;
                             char nm[40]; if (bi >= 0) bot_log("rush: %s goes to %s M-COM %d (%.0f m)", player_name(H->bots[bi], nm, sizeof nm), g_mcomState[k] ? "defuse" : "arm", k, sqrtf(bd)); }
        }
        int i = g_mcomOp[k];
        if (i < 0) continue;
        BotDrive *d = DRIVE(i); char *so = player_soldier(H->bots[i]); float me[3];
        if (!so || !safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
        float a = g_mcomSide[k] * 0.7853982f + (is_obl_mode() ? 3.1415927f : 0.0f), fx =   // (Obliteration: the plant point is on the crate's FRONT, local z +0.8 - Rush's panel the back, -0.22; Hangar 21 12:27 a carrier held E on the wrong side)
            g_mcomFwd[k][0] * cosf(a) - g_mcomFwd[k][2] * sinf(a), fz = g_mcomFwd[k][0] * sinf(a) + g_mcomFwd[k][2] * cosf(a);
        int oblT = is_obl_mode();
        float back = oblT ? 1.0f : 0.9f;   // (Obliteration: the user, 2026-11-05 - a laptop on the crate: right up against it, looking slightly down, holding E)   // (Obliteration: the plant / defuse point is 0.82 m out on the crate's front, 1.26 m up - stand 1.5 m out; Rush's panel is
                                           //  near the crate's middle, -0.22)
        float sx = mp[0] - fx * back, sz = mp[2] - fz * back, dd = sqrtf((me[0] - sx) * (me[0] - sx) + (me[2] - sz) * (me[2] - sz));
        float pp[3] = {mp[0] + (oblT ? g_mcomFwd[k][0] * 0.45f : 0.0f), mp[1] + (oblT ? 1.0f : 0.6f), mp[2] + (oblT ? g_mcomFwd[k][2] * 0.45f : 0.0f)};   // what it looks at (the laptop, below the eyes)
        int sees;
        {   // nothing solid between its eyes and that point (Zavod 12:48: a defender "defused" from outside the bunker wall, 1.8 m from the crate)
            float eye[3] = {me[0], me[1] + 1.6f, me[2]}, ex = pp[0] - eye[0], ez = pp[2] - eye[2], el = sqrtf(ex * ex + ez * ez) + 1e-3f;
            float to[3] = {pp[0] - ex / el * 0.45f, pp[1], pp[2] - ez / el * 0.45f};   // (stops short of the crate itself)
            float hit[3]; sees = !oblT || el < 0.6f || !ray_hit(eye, to, hit, NULL);   // (Obliteration only: Rush's panel point is inside its crate - VERIFIED as it was)
        }
        if (fabsf(me[1] - mp[1]) > 0.6f) dd += 10.0f;   // (not at its base: above it / on it - walk to the spot first)   // (not on its level: Golmud 11:08 a defender "defused" from the bunker roof 11 m above it)
        d->enemy = NULL; d->on = 1; d->manual = 1; g_driveTy[i] = mp[1];
        {   // BF3 rush_brain_tick: the panel has no grid cell of its own (the crate fills it) - in front of it, within 4 m, on its level:
            // the last metres straight on (Wavebreaker 11:15: a defender circled 4-7 m from it on routes round the crates for 30 s)
            float front = (me[0] - mp[0]) * -fx + (me[2] - mp[2]) * -fz, rx = me[0] - sx, rz = me[2] - sz;
            g_directGoal[i] = front > 0.0f && rx * rx + rz * rz < 4.0f * 4.0f && fabsf(me[1] - mp[1]) < 0.6f;
        }
        float cxm = me[0] - mp[0], czm = me[2] - mp[2];
        int touching = cxm * cxm + czm * czm < (oblT ? 1.6f : 1.8f) * (oblT ? 1.6f : 1.8f) && fabsf(me[1] - mp[1]) < 0.6f && sees;   // (feet at its base: not standing ON the crate -
        //  a defender jumped down a trench onto it and "defused" from on top for 10 s, Paracel 11:35)   // (against the M-COM: hold E there, like a player - it
        // bumped the crate 1.2 m short of its exact spot, stepped aside, came back, again and again - Paracel 11:32; arm 2.5 s / defuse 5 s)
        if (!sees && dd <= 1.0f) dd = 1.5f;   // (at its spot but behind something: not there yet)
        if (dd > 1.0f && !touching && !g_mcomHoldAt[k]) { d->mode = 1; d->tx = sx; d->tz = sz; g_stopNear[i] = 0.5f; d->sprint = dd > 15.0f; continue; }   // (to its spot in front of it)
        if (g_mcomHoldAt[k] && fabsf(me[1] - mp[1]) > 0.6f) { g_mcomHoldAt[k] = 0; g_inject[i].n = 0; continue; }   // (knocked up onto it mid-hold: off again)
        d->mode = 0; d->fwd = d->strafe = 0;
        d->aimOn = 1; d->aimAt[0] = 0; g_aimPtOn[i] = 1; g_aimPt[i][0] = pp[0]; g_aimPt[i][1] = pp[1]; g_aimPt[i][2] = pp[2];
        // (a human's E at an M-COM - inwatch 2026-11-05 08:59: 5bdca916 AND 5dcb783a held together; the second is the one the M-COM's
        //  interaction data names at +0x88 - interact alone never armed)
        g_inject[i].hash[0] = IN_INTERACT; g_inject[i].val[0] = 1; g_inject[i].hash[1] = 0x5dcb783au; g_inject[i].val[1] = 1; g_inject[i].n = 2;
        if (!g_mcomHoldAt[k]) { char nm[40]; g_mcomHoldAt[k] = H->frame; bot_log("rush: %s %s M-COM %d (side %d)", player_name(H->bots[i], nm, sizeof nm), g_mcomState[k] ? "defuses" : "arms", k, g_mcomSide[k]); }
        if (H->frame - g_mcomHoldAt[k] > 10 * 60) {   // 10 s held and still not armed / defused (arming takes ~2.5 s): the next of 8 spots round it
            g_mcomSide[k] = (unsigned char)((g_mcomSide[k] + 1) % 8); g_mcomHoldAt[k] = 0; g_inject[i].n = 0;
            bot_log("rush: M-COM %d - 10 s of holding, side %d next", k, g_mcomSide[k]);
        }
    }
}
// The brain's Rush part (everyone but the operators - BF3 rush_brain_tick): a spot 6-14 m round its squad's live M-COM by its number
// (defenders near an armed one: that one); defenders: on the attackers' side of it (within ~60 deg either way of where they are),
// 8-20 m out, a new spot every 25 s (the user, BF3 2026-10-22: "cover both, favour the enemy's side"); no route to a spot: the next
// one round (6 tries, then it holds where it is); there: it faces out (defenders lay their gadgets - place_tick).
static int rush_brain(int i, BotDrive *d, const float *pos)
{
    static unsigned roamAt[MAX_BOTS], tryAt[MAX_BOTS]; static unsigned char roamN[MAX_BOTS], gtry[MAX_BOTS], gtgt[MAX_BOTS], facing[MAX_BOTS];
    if (!g_mcomN || !g_rushAtt || !is_rush_mode()) return 0;
    int live[MAX_MCOM], nl = rush_live(live);
    if (!nl) return 0;
    int team = player_team(H->bots[i]), att = team == g_rushAtt, sq = player_squad(H->bots[i]), tgt = live[(sq > 0 ? sq - 1 : i) % nl];
    if (!att) for (int q = 0; q < nl; q++) { float *m = g_mcomPos[live[q]]; if (g_mcomState[live[q]] == 1 && (m[0] - pos[0]) * (m[0] - pos[0]) + (m[2] - pos[2]) * (m[2] - pos[2]) < 80.0f * 80.0f) tgt = live[q]; }
    float *mp = g_mcomPos[tgt];
    if (gtgt[i] != tgt + 1) { gtgt[i] = (unsigned char)(tgt + 1); gtry[i] = 0; }
    if (d->mode == 3 && !g_pathN[i] && g_pathAt[i] && H->frame - tryAt[i] > 3 * 60 && gtry[i] < 6) { gtry[i]++; tryAt[i] = H->frame; }   // (no route there: the next spot)
    float ang = i * 2.39996f + gtry[i] * 1.05f, r = 6.0f + (float)((i + gtry[i]) * 37 % 9);
    int armedT = g_mcomState[tgt] == 1;   // (armed: its defuser goes in - the panel code; everyone else covers it 25-35 m out, out of the blast)
    if (!att && g_rushAttCOk) {
        if (H->frame - roamAt[i] > 25 * 60) { roamAt[i] = H->frame; roamN[i]++; gtry[i] = 0; }
        float base = atan2f(g_rushAttC[0] - mp[0], g_rushAttC[1] - mp[2]);
        ang = base + (float)((i * 3 + roamN[i] * 5 + gtry[i]) % 7 - 3) * 0.35f;
        r = 8.0f + (float)((i * 13 + roamN[i] * 7) % 13);
    }
    if (armedT) r = 25.0f + (float)((i * 7 + gtry[i]) % 11);
    float gx = mp[0] + sinf(ang) * r, gz = mp[2] + cosf(ang) * r;
    if (gtry[i] >= 6) { gx = d->mode == 3 ? d->tx : pos[0]; gz = d->mode == 3 ? d->tz : pos[2]; }   // (none of 6 reachable: holds where it is)
    if (d->mode != 3 || fabsf(d->tx - gx) > 0.5f || fabsf(d->tz - gz) > 0.5f) { g_pathN[i] = 0; g_pathAt[i] = 0; }
    d->on = 1; d->mode = 3; d->tx = gx; d->tz = gz; g_stopNear[i] = 2.0f;
    float ox = pos[0] - mp[0], oz = pos[2] - mp[2], ol = sqrtf(ox * ox + oz * oz) + 1e-3f;
    int there = (pos[0] - gx) * (pos[0] - gx) + (pos[2] - gz) * (pos[2] - gz) < 2.5f * 2.5f && !d->enemy;
    if (there) {   // (BF3: there - facing out)
        d->aimOn = 1; d->aimAt[0] = 0; g_aimPtOn[i] = 3; g_aimPt[i][0] = pos[0] + ox / ol * 20.0f; g_aimPt[i][1] = pos[1] + 1.5f; g_aimPt[i][2] = pos[2] + oz / ol * 20.0f; facing[i] = 1;
    } else if (facing[i]) { facing[i] = 0; if (g_aimPtOn[i] == 3) { g_aimPtOn[i] = 0; if (!d->enemy) d->aimOn = 0; } }
    return 1;
}
// ---- Obliteration (2026-11-05, with the user on Siege): BF3's CTF roles on BF4's one neutral bomb. The targets are the M-COM objects
// (rush_scan: cratemilitary_01_obl crates + arm / defuse interaction pairs, the same live / ARMED / destroyed state); each belongs to
// the team that spawns nearer it. The bomb: the active ServerTrackPlayerEntity (+0x250 = where it is - VERIFIED: it follows the
// carrier, goes back to its stock spot on a reset); its carrier: the live soldier on it (2.5 m) while it moves, kept while within 4 m.
// Roles (BF3 ctf_brain_tick): carrier - to the nearest live enemy target, plants it (the M-COM panel code, only the carrier may);
// chase - the enemy carries it: half the team, defenders and anyone within 150 m; grab - it is free: the other half and anyone within
// 200 m (not defenders) walk onto it; escort - our carrier's squad mates; defend - every 3rd squad holds our live targets (8-20 m out,
// gadgets); an ARMED target of ours: the nearest of us defuses it (as Rush). Anyone else pushes on the enemy target nearest the bomb. ----
static int is_obl_mode(void) { char m[48] = ""; chat_game_mode(m, sizeof m); return strstr(m, "Obliteration") != NULL; }
static char *g_bombEnt, *g_bombCarrier; static int g_mcomOwner[MAX_MCOM];
static void obl_update(void)   // once a second
{
    static uint64_t lvl; static float last[3]; static double sp[3][2]; static int spn[3]; static char *lastSo[128], *lastPl[128];
    if (lvl != current_level()) { lvl = current_level(); g_bombOk = 0; g_bombEnt = NULL; g_bombCarrier = NULL; memset(sp, 0, sizeof sp); memset(spn, 0, sizeof spn);
                                  memset(lastSo, 0, sizeof lastSo); memset(lastPl, 0, sizeof lastPl); for (int k = 0; k < MAX_MCOM; k++) g_mcomOwner[k] = 0; }
    {   // the bomb tracker: the one with a position (the others read 0, 0, 0)
        LONG nt = InterlockedExchange(&g_trackScanN, -1); static char *tk[MAX_TRACK]; static int ntk;
        if (nt >= 0) { ntk = nt; for (int k = 0; k < nt; k++) tk[k] = g_trackScan[k]; }
        // one tracker per bomb spawn spot, each keeping its LAST position once the bomb resets (Hangar 21 12:45: five held stale spots - the
        // first one found was followed while another carrier walked the bomb to a target unseen): the one that moved most recently
        static char *tkSeen[MAX_TRACK]; static float tkPos[MAX_TRACK][3]; static unsigned tkMoved[MAX_TRACK];
        char *best = NULL; float p[3]; unsigned bestAt = 0;
        for (int k = 0; k < ntk; k++) {
            if (rd64(tk[k]) != (uint64_t)EXE(VT_TRACK_PLAYER) || !safe_read(tk[k] + 0x250, p, 12) || !sane_pos(p) || (fabsf(p[0]) < 0.5f && fabsf(p[2]) < 0.5f)) continue;
            if (tkSeen[k] != tk[k]) { tkSeen[k] = tk[k]; memcpy(tkPos[k], p, 12); tkMoved[k] = 0; }
            else if (fabsf(p[0] - tkPos[k][0]) + fabsf(p[2] - tkPos[k][2]) > 0.2f) { memcpy(tkPos[k], p, 12); tkMoved[k] = H->frame ? H->frame : 1; }
            if (tkMoved[k] > bestAt || (!best && !bestAt)) { bestAt = tkMoved[k]; best = tk[k]; }
        }
        if (best != g_bombEnt) { g_bombEnt = best; if (bestAt) bot_log("obl: the bomb tracker is %p", best); }
        g_bombOk = best && bestAt && safe_read(best + 0x250, g_bombPos, 12);   // (a tracker that never moved is no bomb - its model shows below)
        // on the ground (its spawn spot / dropped): the visible bomb model - the tracker has no position before the first pickup (Hangar 21 12:24)
        LONG nm = InterlockedExchange(&g_bombModelScanN, -1); static char *bm[MAX_BOMB_MODELS]; static int nbm;
        if (nm >= 0) { nbm = nm; for (int k = 0; k < nm; k++) bm[k] = g_bombModelScan[k]; }
        for (int k = 0; k < nbm; k++) {
            if (rd64(bm[k]) != (uint64_t)EXE(VT_STATIC_MODEL) || !(rd32(bm[k] + 0x18) & 0x10) || !rd64(bm[k] + 0x40)) continue;   // (shown: 2238121f, hidden 0038120f)
            float q[3]; if (!safe_read(bm[k] + 0x240, q, 12) || !sane_pos(q) || (fabsf(q[0]) < 0.5f && fabsf(q[2]) < 0.5f)) continue;
            static char *shown; if (shown != bm[k]) { shown = bm[k]; bot_log("obl: the bomb lies at (%.0f, %.0f, %.0f)", q[0], q[1], q[2]); }
            memcpy(g_bombPos, q, 12); g_bombOk = 2; break;   // (2: on the ground - nobody carries it)
        }
    }
    char *pls[128]; int np = all_players(pls, 128);
    for (int q = 0; q < np && q < 128; q++) {   // each team's spawns (a target is the nearer team's)
        char *so = player_soldier(pls[q]); int t = player_team(pls[q]); float p[3];
        if (lastPl[q] != pls[q]) { lastPl[q] = pls[q]; lastSo[q] = so; continue; }
        if (!so || so == lastSo[q]) { if (!so) lastSo[q] = NULL; continue; }
        lastSo[q] = so;
        if ((t == 1 || t == 2) && safe_read(so + OFF_SOLDIER_POS, p, 12) && sane_pos(p) && spn[t] < 8 &&   // (8 a side, then the owners stay put - they
            (!g_bombOk || (p[0] - g_bombPos[0]) * (p[0] - g_bombPos[0]) + (p[2] - g_bombPos[2]) * (p[2] - g_bombPos[2]) > 60.0f * 60.0f)) {   //  flipped every few spawns, Hangar 21 12:24;
            sp[t][0] += p[0]; sp[t][1] += p[2]; spn[t]++; }                                                         //  and not a spawn on a squad mate by the bomb)
    }
    static int fromGame; static uint64_t fgLvl;   // owners set from the game's plant switches (see below) - final for the level
    if (fgLvl != current_level()) { fgLvl = current_level(); fromGame = 0; }
    if (g_bombCarrier && g_bombOk == 1) {   // the carrier's team may plant only at the other team's targets: the game switches the plant half on there
        int ct = player_team(g_bombCarrier), on = 0, off = 0, own[MAX_MCOM];
        for (int k = 0; k < g_mcomN; k++) { own[k] = 0; if (g_mcomState[k] > 1 || !g_mcomEnt[k][0]) continue;
            if (rd32(g_mcomEnt[k][0] + 0x18) & 0x10) { own[k] = 3 - ct; on++; } else { own[k] = ct; off++; } }
        if ((ct == 1 || ct == 2) && on && off) {
            for (int k = 0; k < g_mcomN; k++) if (own[k] && own[k] != g_mcomOwner[k]) { g_mcomOwner[k] = own[k]; bot_log("obl: target %d at (%.0f, %.0f) is team %d's (the game: plantable for the carrier's team %d)", k, g_mcomPos[k][0], g_mcomPos[k][2], own[k], ct); }
            fromGame = 1;
        }
    }
    int there[MAX_MCOM], nth = 0;
    for (int k = 0; k < g_mcomN; k++) if (g_mcomState[k] <= 1) there[nth++] = k;   // (the targets still standing - not the parked copies)
    if (!fromGame && spn[1] >= 3 && spn[2] >= 3 && nth >= 2) {   // the targets in two groups (one a side), each group to the team that spawns nearer it - per target
        // "the nearer team" gave Titan's 12 all to team 1 (team 2 spawns far off both, 12:15)
        // the best even split (exhaustive: the 2-means mixed Hangar 21's south and north groups, 12:32): the two halves with the least spread
        int grp[MAX_MCOM] = {0}; float ca[2] = {0, 0}, cb[2] = {0, 0}, bestCost = 1e30f; unsigned bestMask = 0, nk = (unsigned)nth;
        for (unsigned mask = 0; mask < (1u << nk); mask++) {
            if (!(mask & 1) || __builtin_popcount(mask) != (int)(nk / 2)) continue;
            float sa[2] = {0, 0}, sb[2] = {0, 0}, cost = 0; int na2 = 0, nb2 = 0;
            for (unsigned q = 0; q < nk; q++) { float *p = g_mcomPos[there[q]]; if (mask & (1u << q)) { sa[0] += p[0]; sa[1] += p[2]; na2++; } else { sb[0] += p[0]; sb[1] += p[2]; nb2++; } }
            if (!na2 || !nb2) continue;
            sa[0] /= na2; sa[1] /= na2; sb[0] /= nb2; sb[1] /= nb2;
            for (unsigned q = 0; q < nk; q++) { float *p = g_mcomPos[there[q]], *m = (mask & (1u << q)) ? sa : sb; cost += (p[0] - m[0]) * (p[0] - m[0]) + (p[2] - m[1]) * (p[2] - m[1]); }
            if (cost < bestCost) { bestCost = cost; bestMask = mask; ca[0] = sa[0]; ca[1] = sa[1]; cb[0] = sb[0]; cb[1] = sb[1]; }
        }
        for (unsigned q = 0; q < nk; q++) grp[there[q]] = (bestMask & (1u << q)) ? 0 : 1;
        float m1[2] = {(float)(sp[1][0] / spn[1]), (float)(sp[1][1] / spn[1])}, m2[2] = {(float)(sp[2][0] / spn[2]), (float)(sp[2][1] / spn[2])};
        #define D2(p, q) (((p)[0] - (q)[0]) * ((p)[0] - (q)[0]) + ((p)[1] - (q)[1]) * ((p)[1] - (q)[1]))
        int aIs1 = sqrtf(D2(ca, m1)) + sqrtf(D2(cb, m2)) <= sqrtf(D2(ca, m2)) + sqrtf(D2(cb, m1));
        #undef D2
        for (int k0 = 0; k0 < nth; k0++) { int k = there[k0];
            int o = (grp[k] == 0) == aIs1 ? 1 : 2;
            if (o != g_mcomOwner[k]) { g_mcomOwner[k] = o; bot_log("obl: target %d at (%.0f, %.0f) is team %d's", k, g_mcomPos[k][0], g_mcomPos[k][2], o); }
        }
    }
    if (!g_bombOk) { g_bombCarrier = NULL; return; }
    if (g_bombOk == 2) {   // its model shows on the ground: free (a switch between the tracker and the model read as "moving" - a false carrier, 12:28)
        memcpy(last, g_bombPos, 12);
        if (g_bombCarrier) { bot_log("obl: the bomb is free at (%.0f, %.0f)", g_bombPos[0], g_bombPos[2]); g_bombCarrier = NULL; }
        return;
    }
    float mv = sqrtf((g_bombPos[0] - last[0]) * (g_bombPos[0] - last[0]) + (g_bombPos[2] - last[2]) * (g_bombPos[2] - last[2]));
    memcpy(last, g_bombPos, 12);
    char *c = NULL; float bd = 1e30f;
    for (int q = 0; q < np; q++) {
        char *so = player_soldier(pls[q]); float p[3];
        if (!so || !safe_read(so + OFF_SOLDIER_POS, p, 12)) continue;
        float dx = p[0] - g_bombPos[0], dz = p[2] - g_bombPos[2], d2 = dx * dx + dz * dz;
        if (fabsf(p[1] - g_bombPos[1]) < 3.0f && d2 < bd) { bd = d2; c = pls[q]; }
    }
    char *nc = c && ((c == g_bombCarrier && bd < 4.0f * 4.0f) || (mv > 0.3f && bd < 2.5f * 2.5f)) ? c : NULL;
    if (nc != g_bombCarrier) {
        char nm[40];
        if (nc) bot_log("obl: %s (team %d) carries the bomb", player_name(nc, nm, sizeof nm), player_team(nc));
        else bot_log("obl: the bomb is free at (%.0f, %.0f)", g_bombPos[0], g_bombPos[2]);
        g_bombCarrier = nc;
    }
}
static int obl_target_for(int team, const float *from)   // the nearest live enemy target
{
    int best = -1; float bd = 1e30f;
    for (int k = 0; k < g_mcomN; k++) {
        if (g_mcomState[k] != 0 || !g_mcomOwner[k] || g_mcomOwner[k] == team) continue;
        float dx = g_mcomPos[k][0] - from[0], dz = g_mcomPos[k][2] - from[2], d2 = dx * dx + dz * dz;
        if (d2 < bd) { bd = d2; best = k; }
    }
    return best;
}
static int obl_need(int k, int *onlyBot)   // who works target k's panel: the carrier plants (its target only), its owners defuse
{
    *onlyBot = -1;
    if (!g_mcomOwner[k]) return 0;
    if (g_mcomState[k] == 1) return g_mcomOwner[k];
    if (g_mcomState[k] != 0 || !g_bombCarrier) return 0;
    int cb = bot_index(g_bombCarrier), t = player_team(g_bombCarrier); char *so = player_soldier(g_bombCarrier); float p[3];
    if (cb < 0 || t == g_mcomOwner[k] || !so || !safe_read(so + OFF_SOLDIER_POS, p, 12) || obl_target_for(t, p) != k) return 0;
    *onlyBot = cb; return t;
}
static const char *const kOblRoles[] = {"-", "carries the bomb to a target", "chases the enemy carrier", "goes for the bomb", "escorts our carrier", "defends our targets", "pushes on a target"};
static int obl_brain(int i, BotDrive *d, const float *pos)
{
    static unsigned char role[MAX_BOTS];
    if (!is_obl_mode() || !g_bombOk) return 0;
    char *pl = H->bots[i], nm[40]; int t = player_team(pl), sq = player_squad(pl), defend = sq > 0 && sq % 3 == 0, half = i & 1, r = 0;
    if (t != 1 && t != 2) return 0;
    char *c = g_bombCarrier, *cs = c ? player_soldier(c) : NULL; float cp[3] = {0, 0, 0}, gx = 0, gz = 0, stop = 3.0f;
    if (cs) safe_read(cs + OFF_SOLDIER_POS, cp, 12);
    float bx = g_bombPos[0] - pos[0], bz = g_bombPos[2] - pos[2], bd = sqrtf(bx * bx + bz * bz);
    int armedK = -1;   // a planted target (the bomb lies on it): no pickup; only its defuser goes in - the rest keep 25-35 m off (the user, 2026-11-05:
    for (int k = 0; k < g_mcomN; k++) if (g_mcomState[k] == 1) armedK = k;   //  "my friendly ai crowded around the soon to blow up mcom ... killed them all")
    if (armedK >= 0 && g_mcomOp[armedK] != i) {
        static unsigned char spot[MAX_BOTS];
        float *m = g_mcomPos[armedK], ang = i * 2.39996f + spot[i] * 0.9f, rr = 25.0f + (float)(i * 7 % 11);
        float ox = pos[0] - m[0], oz = pos[2] - m[2];
        if (ox * ox + oz * oz > 45.0f * 45.0f && player_team(pl) != g_mcomOwner[armedK]) return 0;   // (far off and not ours: its usual job)
        gx = m[0] + sinf(ang) * rr; gz = m[2] + cosf(ang) * rr;
        if (role[i] != 7) { role[i] = 7; bot_log("obl: %s keeps out of the blast at target %d (%.0f m off)", player_name(pl, nm, sizeof nm), armedK, rr); }
        if (d->mode != 3 || fabsf(d->tx - gx) > 4.0f || fabsf(d->tz - gz) > 4.0f) { d->tx = gx; d->tz = gz; }
        d->on = 1; d->mode = 3; g_stopNear[i] = 3.0f;
        return 1;
    }
    if (c == pl) { int k = obl_target_for(t, pos); if (k >= 0) { r = 1; gx = g_mcomPos[k][0]; gz = g_mcomPos[k][2]; stop = 2.0f; } }
    else if (c && cs && player_team(c) != t && (!half || defend || bd < 150.0f)) { r = 2; gx = cp[0]; gz = cp[2]; stop = 3.0f; }
    else if (!c && !defend && (half || bd < 200.0f)) { r = 3; gx = g_bombPos[0]; gz = g_bombPos[2]; stop = 0.3f; }   // (the pickup needs a touch)
    else if (c && cs && player_team(c) == t && !defend && player_squad(c) == sq) { r = 4; gx = cp[0]; gz = cp[2]; stop = 5.0f; }
    if (!r) {   // defend ours / push on theirs: a spot 8-20 m round a live target (defenders: ours, by squad; else the enemy's nearest the bomb)
        int ks[MAX_MCOM], nk = 0;
        for (int k = 0; k < g_mcomN; k++) if (g_mcomState[k] <= 1 && g_mcomOwner[k] && (defend ? g_mcomOwner[k] == t : g_mcomOwner[k] != t)) ks[nk++] = k;
        if (!nk) return 0;
        int k = ks[(sq > 0 ? sq : i) % nk];
        if (!defend) { float kb = 1e30f; for (int q = 0; q < nk; q++) { float x = g_mcomPos[ks[q]][0] - g_bombPos[0], z = g_mcomPos[ks[q]][2] - g_bombPos[2]; if (x * x + z * z < kb) { kb = x * x + z * z; k = ks[q]; } } }
        static unsigned roamAt[MAX_BOTS]; static unsigned char roamN[MAX_BOTS];
        if (H->frame - roamAt[i] > 25 * 60) { roamAt[i] = H->frame; roamN[i]++; }
        float ang = i * 2.39996f + roamN[i] * 1.3f, rr = 8.0f + (float)((i * 13 + roamN[i] * 7) % 13);
        r = defend ? 5 : 6; gx = g_mcomPos[k][0] + sinf(ang) * rr; gz = g_mcomPos[k][2] + cosf(ang) * rr; stop = 2.0f;
    }
    if (r != role[i]) { role[i] = (unsigned char)r; bot_log("obl: %s %s (%.0f m)", player_name(pl, nm, sizeof nm), kOblRoles[r], sqrtf((gx - pos[0]) * (gx - pos[0]) + (gz - pos[2]) * (gz - pos[2]))); }
    if (d->mode != 3 || fabsf(d->tx - gx) > 4.0f || fabsf(d->tz - gz) > 4.0f) { d->tx = gx; d->tz = gz; }   // (a moving goal: the route re-plans past 5 m)
    d->on = 1; d->mode = 3; g_stopNear[i] = stop;
    return 1;
}
// The mode's objective for bot i where there are no flags (BF3 bot_objective): Rush - its squad's live M-COM; Obliteration - the bomb
// (free: where it lies; carried by them: the carrier; by us: the enemy target nearest our carrier); TDM - the nearest enemy.
static int mode_goal(int i, const float *from, float *out)
{
    char *pl = H->bots[i]; int team = player_team(pl), sq = player_squad(pl);
    if (team != 1 && team != 2) return 0;
    if (is_rush_mode() && g_mcomN) {
        int live[MAX_MCOM], nl = rush_live(live);
        if (!nl) return 0;
        memcpy(out, g_mcomPos[live[(sq > 0 ? sq - 1 : i) % nl]], 12); return 1;
    }
    if (is_obl_mode() && g_bombOk) {
        char *c = g_bombCarrier, *cs = c ? player_soldier(c) : NULL; float cp[3];
        if (cs && safe_read(cs + OFF_SOLDIER_POS, cp, 12)) {
            if (player_team(c) == team) { int k = obl_target_for(team, cp); if (k >= 0) { memcpy(out, g_mcomPos[k], 12); return 1; } }
            memcpy(out, cp, 12); return 1;
        }
        memcpy(out, g_bombPos, 12); return 1;
    }
    {   // TDM / anything else without flags: the nearest live enemy
        char *pls[128]; int n = all_players(pls, 128); float bd = 1e30f; int ok = 0;
        for (int k = 0; k < n; k++) { char *es = player_team(pls[k]) == 3 - team ? player_soldier(pls[k]) : NULL; float q[3];
            if (!es || !safe_read(es + OFF_SOLDIER_POS, q, 12)) continue;
            float dd = (q[0] - from[0]) * (q[0] - from[0]) + (q[2] - from[2]) * (q[2] - from[2]);
            if (dd < bd) { bd = dd; memcpy(out, q, 12); ok = 1; } }
        return ok;
    }
}
static void brain_tick(void)
{
    if (!g_brain || H->frame % 15) return;   // 4 x a second is plenty
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *so = player_soldier(H->bots[i]);
        if (!so || g_giveOn[i] || g_ssK >= 0 || d->manual || d->mode == 1 || d->mode == 2 || player_vehicle(H->bots[i])) {
            if (g_hold[i]) { g_hold[i] = 0; if (g_aimPtOn[i] == 1) { g_aimPtOn[i] = 0; d->aimOn = 0; } }
            if (!so) g_secFlag[i] = -1; if (player_vehicle(H->bots[i]) && d->mode == 3) { d->mode = 0; d->fwd = d->turn = d->strafe = 0; } continue; }
        float pos[3];
        if (!safe_read(so + OFF_SOLDIER_POS, pos, 12)) continue;
        int team = player_team(H->bots[i]), best = -1;
        float bd = 1e30f, fp[3];
        if (rush_brain(i, d, pos)) continue;
        if (obl_brain(i, d, pos)) continue;
        {   // BF3 Deathmatch (TDM / SQDM - no flag with a position): walk to the nearest live enemy on foot; a new pick every 15 s,
            // every 5 s within 40 m; the fight starts the usual way on sight; nobody alive: stay put
            int anyFlag = 0; for (int k = 0; k < g_flagN && !anyFlag; k++) if (flag_pos(k, fp)) anyFlag = 1;
            if (!anyFlag) {
                static unsigned nextAt[MAX_BOTS];
                if (H->frame < nextAt[i]) continue;
                char *pls[128]; int n = all_players(pls, 128); float ed = 1e30f, ep[3] = {0, 0, 0}; char *tgt = NULL;
                for (int k = 0; k < n; k++) { char *es = player_team(pls[k]) == 3 - team && !player_vehicle(pls[k]) ? player_soldier(pls[k]) : NULL; float q[3];
                    if (!es || !safe_read(es + OFF_SOLDIER_POS, q, 12)) continue;
                    float dd = (q[0] - pos[0]) * (q[0] - pos[0]) + (q[2] - pos[2]) * (q[2] - pos[2]); if (dd < ed) { ed = dd; tgt = pls[k]; memcpy(ep, q, 12); } }
                nextAt[i] = H->frame + (ed < 40.0f * 40.0f ? 5 : 15) * 60;
                if (tgt) { d->on = 1; d->mode = 3; d->tx = ep[0]; d->tz = ep[2]; g_stopNear[i] = 3.0f; }
                else if (d->mode == 3) { d->mode = 0; d->fwd = d->turn = 0; }
                continue;
            }
        }
        {   int defend = 0, t = squad_objective(team, player_squad(H->bots[i]), &defend);
            if (g_localFlag[i]) { t = g_localFlag[i] - 1; defend = flag_ours(t, team); }   // (BF3 local objective)
            if (t >= 0 && flag_pos(t, fp)) {
                float tx = fp[0], tz = fp[2];
                if (g_secFlag[i] != t || g_secDefend[i] != defend || (defend && g_hold[i] && H->frame > g_secUntil[i])) {
                    float sp[3], yw;
                    g_secFlag[i] = t; g_secDefend[i] = defend; g_hold[i] = 0;
                    if (flag_sector_spot(i, t, defend, sp, &yw)) { memcpy(g_secPos[i], sp, 12); g_secYaw[i] = yw; }
                    else { g_secPos[i][0] = fp[0]; g_secPos[i][1] = fp[1]; g_secPos[i][2] = fp[2]; g_secYaw[i] = 0; }
                    g_secUntil[i] = H->frame + (unsigned)(20 + rand() % 11) * 60;
                }
                tx = g_secPos[i][0]; tz = g_secPos[i][2];
                if ((BOT_CLASS(i) & 3) == 3 && !is_pilot_bot(i) && t < 16) {   // a Recon: overwatch from a perch
                    if (g_perchFlag[i] != t || g_perchK[i] < 0) { g_perchFlag[i] = t; g_perchK[i] = perch_pick(i, t, -1); g_perchQuiet[i] = H->frame;
                        if (g_perchK[i] >= 0) { char rn[40]; bot_log("brain: %s climbs to a perch over flag #%d (%.0f m up)", player_name(H->bots[i], rn, sizeof rn), t, g_perch[t][g_perchK[i]][1] - fp[1]); } }
                    if (g_perchK[i] >= 0) {
                        float *pp = g_perch[t][g_perchK[i]];
                        tx = pp[0]; tz = pp[2];
                        if (d->enemy) g_perchQuiet[i] = H->frame;
                        else if (g_hold[i] && H->frame - g_perchQuiet[i] > 30 * 60) {   // 30 s quiet on the perch: another one
                            int nk = perch_pick(i, t, g_perchK[i]); if (nk >= 0) { g_perchK[i] = nk; g_hold[i] = 0; g_perchQuiet[i] = H->frame; }
                        }
                    }
                }
                {   // there: hold - crouched, facing out (the fight takes over when an enemy shows)
                    float me2[3] = {pos[0], pos[1], pos[2]};
                    int there = (me2[0] - tx) * (me2[0] - tx) + (me2[2] - tz) * (me2[2] - tz) < 1.6f * 1.6f;
                    if (there && !g_hold[i]) { g_hold[i] = 1; g_secUntil[i] = H->frame + (unsigned)(20 + rand() % 11) * 60; }
                    if (g_hold[i] && !d->enemy) {
                        d->aimOn = 1; d->aimAt[0] = 0; g_aimPtOn[i] = 1;
                        if (g_perchK[i] >= 0 && g_perchFlag[i] == t) { g_aimPt[i][0] = fp[0]; g_aimPt[i][1] = fp[1] + 0.8f; g_aimPt[i][2] = fp[2]; }   // perched: watch the flag
                        else { g_aimPt[i][0] = tx + 20.0f * sinf(g_secYaw[i]); g_aimPt[i][1] = g_secPos[i][1] + 0.4f; g_aimPt[i][2] = tz + 20.0f * cosf(g_secYaw[i]); }
                    }
                }
                if (d->mode != 3 || fabsf(d->tx - tx) > 0.5f || fabsf(d->tz - tz) > 0.5f) {
                    bot_log("brain: bot %d (%s, squad %d) %s flag #%d", i, kClassName[BOT_CLASS(i) & 3], player_squad(H->bots[i]), defend ? "defends" : "attacks", t);
                    g_pathN[i] = 0; g_pathAt[i] = 0;
                }
                d->on = 1; d->mode = 3; d->tx = tx; d->tz = tz; g_stopNear[i] = 1.0f;   // (walk right onto the spot)
                continue;
            }
        }
        if (d->mode == 3) {   // already at / going to a flag that is not ours yet: keep it (no flip-flopping)
            int cur = -1;
            for (int k = 0; k < g_flagN; k++) if (flag_pos(k, fp) && fabsf(fp[0] - d->tx) < 0.5f && fabsf(fp[2] - d->tz) < 0.5f) cur = k;
            if (cur >= 0 && !flag_ours(cur, team)) continue;
        }
        for (int k = 0; k < g_flagN; k++) {
            if (!flag_pos(k, fp) || flag_ours(k, team)) continue;
            float dd = (fp[0] - pos[0]) * (fp[0] - pos[0]) + (fp[2] - pos[2]) * (fp[2] - pos[2]);
            if (dd < bd) { bd = dd; best = k; }
        }
        if (best < 0) { if (d->mode == 3) { d->mode = 0; d->fwd = d->turn = 0; } continue; }   // all ours: stand (BF3 defends - later)
        flag_pos(best, fp);
        if (d->mode != 3 || fabsf(d->tx - fp[0]) > 0.5f || fabsf(d->tz - fp[2]) > 0.5f) {
            bot_log("brain: bot %d (%s) heads for flag #%d at %.0f %.0f (%.0f m)", i, kClassName[BOT_CLASS(i) & 3], best, fp[0], fp[2], sqrtf(bd));
            g_pathN[i] = 0; g_pathAt[i] = 0;
        }
        d->on = 1; d->mode = 3; d->tx = fp[0]; d->tz = fp[2];   // mode 3 = objective: like goto, but holds on the flag
    }
}

// The weapon in a player's hands: its WeaponFiring updated within the last 3 frames whose weapon belongs to the player.
static int player_ammo(char *pl, int *mag, int *reserve)
{
    {   // (2026-11-04 22:05) soldier +0x7f0 = ServerSoldierWeaponsComponent; its weapons at +0x830 (8 slots, ServerSoldierWeapon); a weapon's
        // firing at +0x200 (mag +0x1a0, reserve +0x1a4). The one in hand is the one whose firing updated within 3 frames.
        char *so = player_soldier(pl), *wc = so ? (char *)rd64(so + 0x7f0) : NULL;
        if (wc && rd64(wc) == (uint64_t)EXE(0x0210a430))
            for (int sl = 0; sl < 8; sl++) {
                char *w = (char *)rd64(wc + 0x830 + 8 * sl), *f = w && rd64(w) == (uint64_t)EXE(0x021065d0) ? (char *)rd64(w + 0x200) : NULL;
                if (!f) continue;
                for (int k = 0; k < g_wfN; k++) if (g_wf[k] == f) {
                    if (H->frame - g_wfAt[k] > 3) break;
                    *mag = (int)rd32(f + OFF_WF_MAG); *reserve = (int)rd32(f + OFF_WF_RESERVE);
                    return 1;
                }
            }
    }
    for (int k = 0; k < g_wfN; k++) {
        if (H->frame - g_wfAt[k] > 3) continue;
        char *w = (char *)rd64(g_wf[k] + OFF_WF_WEAPON), *ow = w ? (char *)rd64(w + OFF_WEAPON_PLAYER) : NULL;
        if (!w || !ow || (ow != pl && ow != player_soldier(pl))) continue;   // (owner: the player - or, for some weapons, the soldier: 2026-11-04 22:00)
        *mag = (int)rd32(g_wf[k] + OFF_WF_MAG); *reserve = (int)rd32(g_wf[k] + OFF_WF_RESERVE);
        return 1;
    }
    return 0;
}

// ---- Fighting (BF3 style, first cut): the nearest enemy in sight within FIGHT_RANGE -> stop, aim, burst fire. ----
#define FIGHT_RANGE 150.0f
// BF3 combat rules (2026-11-04 port): detection cone ~154 deg with line of sight, infantry DETECT_RANGE (Recon x2.5), heard
// within HEAR_RANGE whatever the facing; engage within ENGAGE_RANGE (Recon RECON_ENGAGE); on the way to a flag only fights
// within 35 m or in its path (45 deg of the flag direction); after a fight 10 s before the same foe again, 2 s before anyone
// else (no wait within 30 m); Medic / Support / Engineer advance on infantry while firing, a Recon crouches; Support LMG
// bursts 2 s, others 0.4 s.
#define DETECT_RANGE   90.0f
#define HEAR_RANGE     15.0f
#define ENGAGE_RANGE   80.0f
#define RECON_ENGAGE   200.0f
#define DETECT_HALF_COS 0.225f   // cos(77 deg)
static char *g_lastFoe[MAX_BOTS]; static unsigned g_fightEndAt[MAX_BOTS];
static unsigned char g_smMode[MAX_BOTS];
static unsigned char g_fightCrouch[MAX_BOTS];
static int can_see(const float *eye, const float *tgt, float dist)
{
    // start 0.7 m out towards the target: from the eye itself the ray hit the bot's own body ("sees nothing" at 22 m)
    float h[3], a[3], k = dist > 1 ? 0.7f / dist : 0;
    for (int q = 0; q < 3; q++) a[q] = eye[q] + (tgt[q] - eye[q]) * k;
    if (!ray_hit(a, tgt, h, NULL)) return 1;
    float dx = h[0] - eye[0], dy = h[1] - eye[1], dz = h[2] - eye[2];
    return sqrtf(dx * dx + dy * dy + dz * dz) > dist - 1.5f;   // the first thing hit is (at) the target
}
static int vehicle_kind(char *v);
static int vehicle_pos(char *veh, float *p);
enum { VK_NONE_, VK_TANK_, VK_IFV_, VK_AA_, VK_LIGHT_FWD = 4, VK_BOAT_FWD = 5 };
static char g_hunt[MAX_BOTS][24];   // test only: "hunt <bot#> <player>" - fight this player whatever its team
static char *g_fightSoldier[MAX_BOTS]; static unsigned g_fightSoldierAt[MAX_BOTS];
// BF3 long-fight climb (Recon): a fight at range (40 m+) going on for 6 s - once a fight, higher ground within 35 m (3-15 m up)
// that sees the target: it goes there first (25 s at most; the fight waits), then fights from it.
static unsigned g_climbUntil[MAX_BOTS], g_fightStart[MAX_BOTS], g_noFoeSince[MAX_BOTS]; static unsigned char g_fightClimbed[MAX_BOTS];
static float g_climbSpot[MAX_BOTS][3];
static int vantage_find(const float *me, const float *tgt, float *out)
{
    if (!g_nav || g_navBuilding) return 0;
    unsigned seed = (unsigned)(me[0] * 13.0f) ^ (unsigned)(me[2] * 7.0f) ^ H->frame;
    float cand[3][3], csc[3] = {-1, -1, -1};   // the best 3 by height (then nearness) - the first one a route reaches wins
    for (int t = 0; t < 48; t++) {
        seed = seed * 1103515245u + 12345u; float a = (seed >> 8) % 6283 / 1000.0f;
        seed = seed * 1103515245u + 12345u; float r = 6.0f + (seed >> 8) % 29;
        seed = seed * 1103515245u + 12345u; float up = 3.0f + (seed >> 8) % 13;
        float p[3];
        if (!nav_snap(g_nav, me[0] + r * sinf(a), me[1] + up, me[2] + r * cosf(a), p) || p[1] < me[1] + 3.0f || p[1] > me[1] + 15.0f) continue;
        float e[3] = {p[0], p[1] + 1.6f, p[2]}, tc[3] = {tgt[0], tgt[1] + 1.2f, tgt[2]};
        float dd = sqrtf((tc[0] - e[0]) * (tc[0] - e[0]) + (tc[1] - e[1]) * (tc[1] - e[1]) + (tc[2] - e[2]) * (tc[2] - e[2]));
        if (!can_see(e, tc, dd)) continue;
        float sc = p[1] - me[1] - r * 0.1f;   // higher, then nearer
        for (int q = 0; q < 3; q++) if (sc > csc[q]) { for (int z = 2; z > q; z--) { csc[z] = csc[z - 1]; memcpy(cand[z], cand[z - 1], 12); } csc[q] = sc; memcpy(cand[q], p, 12); break; }
    }
    static float pts[64 * 3];
    nav_set_max_expanded(20000);   // (a firing position 35 m away: a short search - 400k-node tests froze a tick for 350 ms)
    for (int q = 0; q < 3 && csc[q] >= 0; q++) {   // (a roof with no way up is no firing position: 3 of 4 climbs timed out, 20:28)
        int n = nav_find_path(g_nav, NULL, me[0], me[1], me[2], cand[q][0], cand[q][1], cand[q][2], pts, 64);
        if (!n) continue;
        float len = 0, *pv = (float *)me;
        for (int k = 0; k < n; k++) { len += sqrtf((pts[k * 3] - pv[0]) * (pts[k * 3] - pv[0]) + (pts[k * 3 + 2] - pv[2]) * (pts[k * 3 + 2] - pv[2])); pv = pts + k * 3; }
        if (len > 100.0f) continue;
        memcpy(out, cand[q], 12); nav_set_max_expanded(250000); return 1;
    }
    nav_set_max_expanded(250000);
    return 0;
}
// Aim down sights. The zoom input (3cb210df) alone does nothing on the server: a player's game also sends a zoom level, +0xa0 in the
// soldier's part of the input state (0 = hip, 1 = the first sight), and the server takes the sights from that.
#define IN_ZOOM                0x3cb210dfu
#define RVA_SOLDIER_INPUT_OFF  0x026113d8   // u32: where the soldier's part begins in the (16-aligned) input state
#define OFF_SOLDIER_INPUT_ZOOM 0xa0
#define ADS_MIN_DIST 8.0f                   // nearer than this it fires from the hip
#define ADS_RAISE    15                     // frames until the sights are up
static void ads_input(int i, void *st)
{
    BotDrive *d = DRIVE(i); char *pl = H->bots[i], *so = player_soldier(pl);
    int want = g_adsUntil[i] > H->frame && so && soldier_health(so) > 0 && !player_vehicle(pl) && !g_inject[i].n && H->frame - d->swapAt > 45
               && H->frame >= d->reloadUntil && H->frame >= d->vaultUntil && H->frame >= d->jumpUntil && !(d->mode && d->sprint);
    for (int k = 0; k < d->nact && k < 5; k++) if (d->act[k] == ACT_GRENADE || d->act[k] == ACT_RELOAD || d->act[k] == ACT_SPRINT) want = 0;
    uint32_t off = rd32(EXE(RVA_SOLDIER_INPUT_OFF)), lvl;
    char *z = (char *)(((uint64_t)st + 15) & ~15ull) + off + OFF_SOLDIER_INPUT_ZOOM;
    g_adsBad = !off || off >= 0x4000 || (off & 7) || !safe_read(z, &lvl, 4) || lvl > 8;
    if (g_adsBad) { g_adsOn[i] = 0; return; }   // (another server build? they fire from the hip, as before)
    if (want) ((SetLevel_t)EXE(RVA_INPUT_SET_LEVEL))(st, IN_ZOOM, 1.0f);
    if (want && !g_adsOn[i]) g_adsSince[i] = H->frame;
    if (want || lvl) *(uint32_t *)z = want;
    g_adsOn[i] = want;
}

static void fight_tick(void)
{
    for (int i = 0; i < H->botCount; i++) {
        BotDrive *d = DRIVE(i);
        char *so = player_soldier(H->bots[i]);
        if (g_passive[i]) { if (d->nact && d->act[0] == ACT_FIRE) d->nact = 0; continue; }
        if (g_climbUntil[i]) {   // a Recon on its way to higher ground (the fight waits)
            float cm[3]; char cn[40];
            int there = so && safe_read(so + OFF_SOLDIER_POS, cm, 12) && (cm[0] - g_climbSpot[i][0]) * (cm[0] - g_climbSpot[i][0]) + (cm[2] - g_climbSpot[i][2]) * (cm[2] - g_climbSpot[i][2]) < 1.5f * 1.5f;
            if (!so || there || H->frame > g_climbUntil[i] || player_vehicle(H->bots[i])) {
                g_climbUntil[i] = 0; d->manual = 0; d->mode = 0; g_stopNear[i] = 0;
                if (so) bot_log("fight: %s %s", player_name(H->bots[i], cn, sizeof cn), there ? "in its firing position" : "gives up the climb");
            } else { d->on = 1; d->manual = 1; d->mode = 1; d->tx = g_climbSpot[i][0]; d->tz = g_climbSpot[i][2]; g_stopNear[i] = 1.0f; continue; }
        }
        if (so != g_fightSoldier[i]) { g_fightSoldier[i] = so; g_fightSoldierAt[i] = H->frame; }   // a new life (spawn / revive)
        if (so && H->frame - g_fightSoldierAt[i] < 2 * 60) continue;                               // BF3: no trigger for 2 s after it
        if (!so || (d->manual && g_smMode[i] != 2) || g_giveOn[i] || g_ssK >= 0 || player_vehicle(H->bots[i])) { if (d->enemy) { d->enemy = NULL; d->aimOn = 0; d->nact = 0; } continue; }
        float me[3];
        if (!safe_read(so + OFF_SOLDIER_POS, me, 12)) continue;
        float eye[3] = {me[0], me[1] + 1.6f, me[2]};
        if ((H->frame + i) % 15 == 0) {   // look round 4 x a second
            char *pl[128]; int n = all_players(pl, 128), team = player_team(H->bots[i]);
            int recon = (BOT_CLASS(i) & 3) == 3 && !is_pilot_bot(i);
            char *best = NULL; float bd = recon ? RECON_ENGAGE : ENGAGE_RANGE, yawMe = 0;
            safe_read(so + OFF_SOLDIER_YAW, &yawMe, 4);
            int toFlag = d->mode == 3 && !g_hold[i];   // on the way to its flag: objective first
            for (int k = 0; k < n; k++) {
                int t = player_team(pl[k]);
                char hn[40];
                int hunted = g_hunt[i][0] && !_stricmp(player_name(pl[k], hn, sizeof hn), g_hunt[i]);
                if (g_hunt[i][0] ? !hunted : (t == team || (t != 1 && t != 2))) continue;
                char *es = player_soldier(pl[k]);
                float ep[3];
                if (!es || !safe_read(es + OFF_SOLDIER_POS, ep, 12)) continue;
                {   char *ev = player_vehicle(pl[k]);   // BF3: riders of open vehicles are shot like infantry; armour / aircraft are not rifle targets
                    if (ev) { int kd = vehicle_kind(ev); if (kd != VK_LIGHT_FWD && kd != VK_BOAT_FWD) continue; if (!vehicle_pos(ev, ep)) continue; } }
                float dx = ep[0] - me[0], dy = ep[1] - me[1], dz = ep[2] - me[2], dd = sqrtf(dx * dx + dy * dy + dz * dz);
                if (dd >= bd) continue;
                if (!hunted) {
                    float hd = sqrtf(dx * dx + dz * dz), c = hd > 0.1f ? (dx * sinf(yawMe) + dz * cosf(yawMe)) / hd : 1;
                    if (dd > HEAR_RANGE && (c < DETECT_HALF_COS || dd > DETECT_RANGE * (recon ? 2.5f : 1.0f))) continue;   // not in view (and not heard)
                    if (toFlag && dd > 35.0f) {   // objective first: only what is in its path
                        float fx = d->tx - me[0], fz = d->tz - me[2], fl = sqrtf(fx * fx + fz * fz);
                        if (fl > 1 && (dx * fx + dz * fz) / (hd * fl + 0.001f) < 0.707f) continue;
                    }
                    if (H->frame - g_fightEndAt[i] < (pl[k] == g_lastFoe[i] ? 10 * 60 : 2 * 60) && dd > 30.0f) continue;   // after a fight
                    if (g_smMode[i] == 2 && dd > 25.0f) continue;   // pushing: only what is close
                }
                float chest[3] = {ep[0], ep[1] + 1.2f, ep[2]};
                if (!can_see(eye, chest, dd)) continue;
                bd = dd; best = pl[k];
            }
            if (best) {
                if (!d->enemy) g_fightStart[i] = H->frame;
                if (d->enemy != best) { char a[40], b2[40]; bot_log("fight: %s sees %s at %.0f m", player_name(H->bots[i], a, sizeof a), player_name(best, b2, sizeof b2), bd); }
                d->enemy = best; d->seenAt = H->frame;
                bot_spot(H->bots[i], best, 0);   // (BF3 detect_tick: identify it first - spotted for the team)
            }
        }
        if (!d->enemy) {
            if (!g_noFoeSince[i]) g_noFoeSince[i] = H->frame;
            if (H->frame - g_noFoeSince[i] > 10 * 60) g_fightClimbed[i] = 0;   // (a new fight later: may climb again)
            if (d->pistol && H->frame - d->swapAt > 60) {   // fight over: back to the primary and reload it
                g_inject[i].hash[0] = IN_PRIMARY; g_inject[i].val[0] = 1; g_inject[i].n = 1;
                d->pistol = 0; d->swapAt = H->frame; d->reloadUntil = H->frame + 150; d->fireFrames = 0;
                bot_log("fight: bot %d back to its primary", i);
            } else if (g_inject[i].n && g_inject[i].hash[0] == IN_PRIMARY && H->frame - d->swapAt > 20) g_inject[i].n = 0;
            else if (!d->pistol && d->reloadUntil > H->frame && H->frame - d->swapAt > 40) { d->nact = 1; d->act[0] = ACT_RELOAD; }
            else if (!d->pistol && H->frame > d->reloadUntil + 120 && (H->frame + i) % 60 == 0) {
                int mg, rs;
                static int magMax[MAX_BOTS]; static char *magSo[MAX_BOTS];   // (the biggest magazine seen this life: a shotgun's 6 is full - it topped up forever)
                if (magSo[i] != so) { magSo[i] = so; magMax[i] = 0; }
                if (player_ammo(H->bots[i], &mg, &rs) && mg >= 0) {
                    if (mg > magMax[i]) magMax[i] = mg;
                    if (rs > 0 && mg < 10 && mg * 3 < magMax[i]) { d->reloadUntil = H->frame + 150; bot_log("fight: bot %d tops up (%d of %d in the magazine)", i, mg, magMax[i]); }
                }
            }
            continue;
        }
        if (H->frame - d->seenAt > 180 || !player_soldier(d->enemy) || bot_index(d->enemy) < -1) {   // 3 s unseen / dead
            g_lastFoe[i] = d->enemy; g_fightEndAt[i] = H->frame;
            d->enemy = NULL; d->aimOn = 0; d->nact = 0; d->aimAt[0] = 0; continue;
        }
        char en[40]; player_name(d->enemy, en, sizeof en);
        d->on = 1; d->aimOn = 1; snprintf(d->aimAt, sizeof d->aimAt, "%s", en);
        {   // BF3: Medic / Support / Engineer advance on infantry while firing (weaving a little), a Recon fires from low (crouched)
            char *es0 = player_soldier(d->enemy); float ep0[3];
            float ed = es0 && safe_read(es0 + OFF_SOLDIER_POS, ep0, 12) ? sqrtf((ep0[0] - me[0]) * (ep0[0] - me[0]) + (ep0[2] - me[2]) * (ep0[2] - me[2])) : 0;
            int recon = (BOT_CLASS(i) & 3) == 3 && !is_pilot_bot(i);
            d->sprint = 0;
            if (!recon && ed > 12.0f && H->frame >= d->reloadUntil) { d->fwd = 0.5f; d->strafe = ((H->frame / 90 + i) & 1) ? 0.5f : -0.5f; }
            else { d->fwd = 0; d->strafe = 0; }
            g_fightCrouch[i] = recon;
            g_noFoeSince[i] = 0;
            if (recon && !g_fightClimbed[i] && ed > 40.0f && H->frame - g_fightStart[i] > 6 * 60 && H->frame - d->seenAt < 30 && plan_budget_left()) {   // a long fight at range: higher ground
                g_fightClimbed[i] = 1;
                char cn[40], tn[40];
                double vt0 = perf_now_ms(); int vf = vantage_find(me, ep0, g_climbSpot[i]); plan_spent(perf_now_ms() - vt0);
                if (vf) {
                    char *foe = d->enemy;
                    g_climbUntil[i] = H->frame + 25 * 60;
                    d->enemy = NULL; d->aimOn = 0; d->nact = 0; d->aimAt[0] = 0; g_fightCrouch[i] = 0;
                    d->on = 1; d->manual = 1; d->mode = 1; d->tx = g_climbSpot[i][0]; d->tz = g_climbSpot[i][2]; g_stopNear[i] = 1.0f;
                    bot_log("fight: %s heads for higher ground (%.1f m up, %.0f m away) to fight %s from", player_name(H->bots[i], cn, sizeof cn), g_climbSpot[i][1] - me[1],
                            sqrtf((g_climbSpot[i][0] - me[0]) * (g_climbSpot[i][0] - me[0]) + (g_climbSpot[i][2] - me[2]) * (g_climbSpot[i][2] - me[2])), player_name(foe, tn, sizeof tn));
                    continue;
                }
            }
        }
        // fire once the aim is close: yaw and pitch error from the soldier's readouts
        char *es = player_soldier(d->enemy);
        float ep[3], yaw, pitch;
        if (!es || !safe_read(es + OFF_SOLDIER_POS, ep, 12) || !safe_read(so + OFF_SOLDIER_YAW, &yaw, 4) || !safe_read(so + OFF_SOLDIER_PITCH, &pitch, 4)) continue;
        float dx = ep[0] - me[0], dz = ep[2] - me[2], dy = (ep[1] + 1.2f) - eye[1];
        float ye = wrap_pi(atan2f(dx, dz) - yaw), pe = atan2f(dy, sqrtf(dx * dx + dz * dz)) - pitch;
        int onTarget = fabsf(ye) < 0.06f && fabsf(pe) < 0.06f;
        unsigned t = H->frame - d->burstAt;
        // Ammo from the weapon's own counters (falls back to trigger time when the weapon is not found).
        int mag = -1, res = -1, haveAmmo = player_ammo(H->bots[i], &mag, &res);
        if (H->frame < d->reloadUntil) { d->nact = H->frame + 130 < d->reloadUntil ? 1 : 0; d->act[0] = ACT_RELOAD; continue; }
        if (haveAmmo) d->fireFrames = mag > 0 ? 0 : 999;   // the real count decides
        if (g_inject[i].n && H->frame - d->swapAt > 20) g_inject[i].n = 0;   // the swap input is held 20 frames
        if (d->fireFrames > 150) {   // magazine (by trigger time) empty
            float edist = sqrtf(dx * dx + dz * dz);
            if (!d->pistol && (haveAmmo ? res <= 0 : edist < 30.0f)) {   // reload first; the sidearm once the primary is dry
                g_inject[i].hash[0] = IN_SECONDARY; g_inject[i].val[0] = 1; g_inject[i].n = 1;
                d->pistol = 1; d->swapAt = H->frame; d->fireFrames = 0; d->burstAt = H->frame + 30;
                static unsigned emptyLogAt[MAX_BOTS];
                if (H->frame - emptyLogAt[i] > 10 * 60) { emptyLogAt[i] = H->frame; bot_log("fight: bot %d primary empty (%d/%d) - pistol (%.0f m)", i, mag, res, edist); }
                if (haveAmmo && res <= 0) g_primaryDry[i] = 1;
            } else if (haveAmmo && res <= 0 && d->pistol) {   // the pistol is dry too: back to the primary (may have been topped up) - every 5 s at
                if (H->frame - d->swapAt < 5 * 60) { d->fireFrames = 0; d->nact = 0; continue; }   //  most (both dry, it flipped weapons every frame, 2026-11-04)
                g_inject[i].hash[0] = IN_PRIMARY; g_inject[i].val[0] = 1; g_inject[i].n = 1; d->pistol = 0; d->swapAt = H->frame; d->fireFrames = 0;
            } else { d->fireFrames = 0; d->reloadUntil = H->frame + 150; d->nact = 1; d->act[0] = ACT_RELOAD; }
            continue;
        }
        int burst = (BOT_CLASS(i) & 3) == 2 && !is_pilot_bot(i) ? 120 : 24;   // BF3: Support LMG bursts 2 s, others 0.4 s; 0.3 s off
        if (onTarget && t > (unsigned)burst + 18) d->burstAt = H->frame, t = 0;
        int raising = 0;
        if (!g_adsBad && sqrtf(dx * dx + dz * dz) > (g_adsOn[i] ? ADS_MIN_DIST - 2.0f : ADS_MIN_DIST) && fabsf(ye) < 0.5f && H->frame - d->seenAt < 45) {
            g_adsUntil[i] = H->frame + 2;
            raising = !g_adsOn[i] || H->frame - g_adsSince[i] < ADS_RAISE;
        }
        if (raising && onTarget) { d->burstAt = H->frame; t = 0; }   // no round before the sights are up
        d->nact = (onTarget && !raising && t < (unsigned)burst) ? 1 : 0;
        if (d->nact) d->fireFrames++;
        d->act[0] = ACT_FIRE;
    }
}

// ---- In-game chat commands (RCON bridge, chat.c) ----
static int chat_is_admin(const char *who)
{
    char dir[MAX_PATH], path[MAX_PATH + 32], line[128];
    GetModuleFileNameA(NULL, dir, sizeof dir);
    *strrchr(dir, '\\') = 0;                        // ...\Battlefield_4_Server
    char *up = strrchr(dir, '\\');
    if (up) *up = 0;                                // ...\Battlefield 4 Server
    snprintf(path, sizeof path, "%s\\BotMod\\admins.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 1;   // no admins file: everyone may
    int ok = 0;
    while (!ok && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *s = line; while (*s == ' ') s++;
        for (char *e = s + strlen(s); e > s && e[-1] == ' '; ) *--e = 0;
        if (*s && *s != '#' && !_stricmp(s, who)) ok = 1;
    }
    fclose(f);
    return ok;
}
static void team_label(int team, char *out, int n)   // the faction from a bot's kit name ("Gameplay/Kits/RUSupport" -> RU)
{
    snprintf(out, n, "team %d", team);
    for (int i = 0; i < H->botCount; i++) {
        if (player_team(H->bots[i]) != team) continue;
        char *kn = (char *)rd64(H->bots[i] + 0x948), str[64] = "";
        uint64_t nn = kn ? rd64(kn + 0x10) : 0;
        if (nn && safe_read((void *)nn, str, 63)) { str[63] = 0; char *k = strstr(str, "Kits/"); if (k && k[5] && k[6]) { snprintf(out, n, "%.2s", k + 5); return; } }
    }
}
static void chat_status(void)
{
    int n[3] = {0}, alive[3] = {0};
    char l1[16], l2[16]; team_label(1, l1, sizeof l1); team_label(2, l2, sizeof l2);
    for (int i = 0; i < H->botCount; i++) {
        int t = player_team(H->bots[i]) == 2 ? 2 : 1;
        n[t]++;
        if (player_soldier(H->bots[i])) alive[t]++;
    }
    chat_say(BOTS_PAUSED ? "[BotMod] %d active of %d wanted - %s %d (%d alive), %s %d (%d alive) - paused (!bots on)" : "[BotMod] %d active of %d wanted - %s %d (%d alive), %s %d (%d alive) - running", H->botCount, WANTED, l1, n[1], alive[1], l2, n[2], alive[2]);
}
static void chat_command(const char *who, const char *text)
{
    bot_log("chat: %s: %s", who, text);
    char cmd[64] = "", arg[64] = "";
    sscanf(text + 1, "%63s %63s", cmd, arg);
    if (!_stricmp(cmd, "bot")) strcpy(cmd, "bots");
    if (!_stricmp(cmd, "maps")) strcpy(cmd, "map");
    if (!_stricmp(cmd, "help")) chat_say("[BotMod] !bots = status | admins: !bots <0-%d>/full !map <name> !map restart | !map = list", MAX_BOTS);
    else if (!_stricmp(cmd, "bots") && !arg[0]) chat_status();
    else if (!_stricmp(cmd, "pos")) {   // BF3 !pos (admins): where am I - position, facing, how much of the nav it reaches
        if (!chat_is_admin(who)) { chat_say("[BotMod] %s: only admins can do that", who); return; }
        char *pl = find_player_by_name(who), *so = pl ? player_soldier(pl) : NULL; float p[3], yaw = 0, np[3];
        if (!so || !safe_read(so + OFF_SOLDIER_POS, p, 12)) { chat_say("[BotMod] %s: not spawned", who); return; }
        safe_read(so + OFF_SOLDIER_YAW, &yaw, 4);
        float deg = yaw * 57.2958f; while (deg < 0) deg += 360.0f; while (deg >= 360.0f) deg -= 360.0f;
        int reach = g_nav && !g_navBuilding ? nav_reach(g_nav, p[0], p[1], p[2], np) : -1;
        chat_say("[BotMod] %s at (%.1f, %.1f, %.1f) facing %.0f - nav reaches %d cells", who, p[0], p[1], p[2], deg, reach);
    }
    else if (!_stricmp(cmd, "bots") && (!_stricmp(arg, "off") || !_stricmp(arg, "on"))) {
        if (!chat_is_admin(who)) { chat_say("[BotMod] %s: only admins can do that", who); return; }
        BOTS_PAUSED = !_stricmp(arg, "off");
        if (BOTS_PAUSED) for (int i = 0; i < H->botCount; i++) { char *so = player_soldier(H->bots[i]); if (so) ((SoldierKill_t)rd64((void *)(rd64(so) + VT_SOLDIER_KILL)))(so, 1); }
        chat_say("[BotMod] bots %s", BOTS_PAUSED ? "paused (!bots on)" : "running");
    }
    else if (!_stricmp(cmd, "bots")) {
        if (!chat_is_admin(who)) { chat_say("[BotMod] %s: only admins can do that", who); return; }
        int n = (!_stricmp(arg, "full") || !_stricmp(arg, "fill")) ? MAX_BOTS : atoi(arg);
        if (n < 0) n = 0;
        if (n > MAX_BOTS) { chat_say("[BotMod] max %d bots - using %d", MAX_BOTS, MAX_BOTS); n = MAX_BOTS; }
        WANTED = n;
        save_bot_count();
        int target[3], humans[3]; char l1[16], l2[16];
        roster_targets(target, humans); team_label(1, l1, sizeof l1); team_label(2, l2, sizeof l2);
        chat_say("[BotMod] %s set the bot count to %d: %s %d, %s %d bots (%d free slots per team kept for players)", who, n, l1, target[1], l2, target[2], HUMAN_SLOTS_PER_TEAM);
    } else if (!_stricmp(cmd, "map")) {
        if (!arg[0]) { chat_map_list(); return; }
        if (!chat_is_admin(who)) { chat_say("[BotMod] %s: only admins can do that", who); return; }
        const char *code = !_stricmp(arg, "restart") ? "restart" : chat_map_code(arg);
        if (!code) { chat_say("[BotMod] unknown map '%s' - type !map for the list", arg); return; }
        chat_map(code, who);
    } else chat_say("[BotMod] unknown command %s - try !help", text);
}

// ---- Commands ----
static void cmd_players(void)
{
    char *pl[128], nm[64];
    int n = all_players(pl, 128);
    char *pm = player_manager();
    bot_log("players: %d (pm %p, max %u)", n, pm, pm ? rd32(pm + OFF_PM_MAX_PLAYERS) : 0);
    for (int i = 0; i < n; i++) {
        uint64_t vt = rd64(pl[i]);
        bot_log("  %p vt+%llx '%s' / '%.23s' team %d%s%s", pl[i], (unsigned long long)(vt - (uint64_t)H->exeBase), player_name(pl[i], nm, sizeof nm),
                pl[i] + OFF_PLAYER_ONLINE_NAME, player_team(pl[i]),
                rd32(pl[i] + OFF_PLAYER_SPECTATOR) & 0xff ? " spectator" : "", bot_index(pl[i]) >= 0 ? " [bot]" : "");
    }
}

#define RVA_JOIN_SQUAD 0x00249970   // bool joinSquad(TeamMgr*, ServerPlayer*, int squad, 0) - admin.movePlayer's second step (0x232fdb)
static int set_squad(char *pl, int squad)
{
    return ((unsigned char (*)(void *, void *, int, int))EXE(RVA_JOIN_SQUAD))(EXE(RVA_TEAM_MGR), pl, squad, 0);
}
static int set_team(char *pl, int team)
{
    return ((AddToTeam_t)EXE(RVA_ADD_TO_TEAM))(EXE(RVA_TEAM_MGR), pl, team, 1, 1);
}

static void cmd_add(const char *args)
{
    char nameBuf[32] = "";
    int team = 0;
    sscanf(args, "%23s %d", nameBuf, &team);
    const char *name = nameBuf;
    void *pm = player_manager();
    if (!pm) { bot_log("add: no ServerPlayerManager yet"); return; }
    if (H->botCount >= MAX_BOTS) { bot_log("add: bot limit %d reached", MAX_BOTS); return; }
    char autoName[32];
    if (!name || !*name) { snprintf(autoName, sizeof autoName, "BOT_%02d", H->botCount + 1); name = autoName; }
    struct { const char *begin, *end, *cap; void *alloc; } str = {name, name + strlen(name), name + strlen(name) + 1, NULL};
    void *pl = ((PmCreatePlayer_t)EXE(RVA_PM_CREATE_PLAYER))(pm, 0, &str, -1, 0);
    if (!pl) { bot_log("add: createPlayer returned NULL (server full?)"); return; }
    int i = H->botCount++;
    H->bots[i] = pl;
    char *p = pl;
    snprintf(p + OFF_PLAYER_ONLINE_NAME, 0x18, "%s", name);
    *(uint64_t *)(p + OFF_PLAYER_ONLINE_ID) = 0xB070000000000000ull + i + 1;   // fake account id, unique per bot
    player_join_messages(p);
    bot_make_input(p);
    if (team <= 0) team = (i % 2) + 1;
    int ok = set_team(p, team);
    char nm[64];
    bot_log("add: created '%s' player=%p name '%s' team %d (%s)", name, pl, player_name(pl, nm, sizeof nm), player_team(p),
            ok ? "ok" : "addToTeam FAILED");
}

// peek <hex addr | +rva> [len hex] - hex dump (qwords), for live reverse engineering
static void cmd_peek(const char *args)
{
    char a[64] = "";
    unsigned len = 0x80;
    sscanf(args, "%63s %x", a, &len);
    if (len > 0x800) len = 0x800;
    char *p = a[0] == '+' ? H->exeBase + strtoull(a + 1, NULL, 16) : (char *)strtoull(a, NULL, 16);
    for (unsigned o = 0; o < len; o += 32) {
        uint64_t q[4] = {0};
        int ok = safe_read(p + o, q, 32);
        bot_log("  %p +%03x: %016llx %016llx %016llx %016llx%s", p + o, o, (unsigned long long)q[0], (unsigned long long)q[1],
                (unsigned long long)q[2], (unsigned long long)q[3], ok ? "" : " (unreadable)");
    }
}

__declspec(dllexport) void botmod_command(char *line)
{
    char verb[32] = "", rest[256] = "";
    sscanf(line, "%31s %255[^\n]", verb, rest);
    bot_log("> %s", line);
    if (!strcmp(verb, "players") || !strcmp(verb, "list")) cmd_players();
    else if (!strcmp(verb, "add")) cmd_add(rest);
    else if (!strcmp(verb, "peek")) cmd_peek(rest);
    else if (!strcmp(verb, "prone")) { int b = -1, on = 1; sscanf(rest, "%d %d", &b, &on);   // prone <bot#> [0|1]: test the prone press / stand up
        if (b >= 0 && b < H->botCount) { g_prone[b] = (unsigned char)on; if (on) g_hitAt[b] = H->frame; /* (as if just hit: hit_tick keeps it down for COVER_HOLD) */ bot_log("prone: bot %d %s", b, on ? "down" : "up"); } }
    else if (!strcmp(verb, "poseall")) { char line[600]; int o = 0;   // every bot: soldier +630 / +634, its hold / crouch / prone state
        for (int b = 0; b < H->botCount && o < 560; b++) { char *so = player_soldier(H->bots[b]); if (!so || player_vehicle(H->bots[b])) continue;
            int crouchAct = 0; BotDrive *d = DRIVE(b); for (int k = 0; k < d->nact; k++) if (d->act[k] == ACT_CROUCH) crouchAct = 1;
            o += snprintf(line + o, sizeof line - o, " %d:%d/%d%s%s", b, (int)rd32(so + OFF_SOLDIER_POSE), (int)rd32(so + OFF_SOLDIER_POSE + 4), crouchAct || g_hold[b] ? "c" : "", g_prone[b] ? "p" : ""); }
        bot_log("poseall:%s", line); }
    else if (!strcmp(verb, "pose")) { int b = atoi(rest); char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL; char nm[40];
        char *pp = bot_pp(b); int na = pp ? *(int *)(pp + PP_NACT) : -1;
        if (so) bot_log("pose: %s soldier +630 %d +634 %d - prone %d, on %d, input acts %d [%d %d %d %d %d] fwd %.1f", player_name(H->bots[b], nm, sizeof nm), (int)rd32(so + OFF_SOLDIER_POSE), (int)rd32(so + OFF_SOLDIER_POSE + 4),
                        g_prone[b], DRIVE(b)->on, na, pp && na > 0 ? *(int *)(pp + PP_ACTS) : 0, pp && na > 1 ? *(int *)(pp + PP_ACTS + 4) : 0, pp && na > 2 ? *(int *)(pp + PP_ACTS + 8) : 0, pp && na > 3 ? *(int *)(pp + PP_ACTS + 12) : 0, pp && na > 4 ? *(int *)(pp + PP_ACTS + 16) : 0, pp ? *(float *)(pp + PP_FORWARD) : 0); else bot_log("pose <bot#>: no soldier"); }
    else if (!strcmp(verb, "spawn")) cmd_spawn(rest);
    else if (!strcmp(verb, "kill")) cmd_kill(rest);
    else if (!strcmp(verb, "spawnfull")) cmd_spawnfull(rest);
    else if (!strcmp(verb, "addp")) cmd_addp(rest);
    else if (!strcmp(verb, "move")) {   // move <bot#> <forward> [strafe] [turn]   (-1..1; "move <bot#> off" = DICE's random input again)
        int b = -1; char w[16] = ""; float f = 0, st = 0, t = 0;
        sscanf(rest, "%d %15s", &b, w);
        if (b < 0 || b >= H->botCount) bot_log("move <bot#> <forward> [strafe] [turn] | move <bot#> off");
        else if (!strcmp(w, "off")) { DRIVE(b)->on = 0; bot_log("move: bot %d back to the engine's random input", b); }
        else {
            sscanf(rest, "%d %f %f %f", &b, &f, &st, &t);
            BotDrive *d = DRIVE(b);
            d->on = 1; d->mode = 0; d->fwd = f; d->strafe = st; d->turn = t; d->manual = 1;
            bot_log("move: bot %d forward %.2f strafe %.2f turn %.2f (actions %d)", b, f, st, t, d->nact);
        }
    }
    else if (!strcmp(verb, "goto") || !strcmp(verb, "follow")) {   // goto <bot#> <x> <z> | follow <bot#> <player|off>
        int b = -1; char w[24] = ""; float x = 0, z = 0;
        sscanf(rest, "%d %23s", &b, w);
        if (b < 0 || b >= H->botCount) bot_log("goto <bot#> <x> <z> | follow <bot#> <player|off>");
        else {
            BotDrive *d = DRIVE(b);
            if (!strcmp(verb, "goto") && sscanf(rest, "%d %f %f", &b, &x, &z) == 3) { d->on = 1; d->mode = 1; d->manual = 1; d->tx = x; d->tz = z; bot_log("goto: bot %d -> %.1f %.1f", b, x, z); }
            else if (!strcmp(verb, "follow") && strcmp(w, "off")) { d->on = 1; d->mode = 2; d->manual = 1; snprintf(d->follow, sizeof d->follow, "%s", w); bot_log("follow: bot %d follows %s", b, w); }
            else { d->mode = 0; d->fwd = d->turn = d->strafe = 0; d->manual = 0; bot_log("%s: bot %d stopped (back to the brain)", verb, b); }
        }
    }
    else if (!strcmp(verb, "snap")) {   // snap a|b <hex addr | bot#>
        char w[8] = "", a[40] = "";
        sscanf(rest, "%7s %39s", w, a);
        char *root = strlen(a) < 3 && atoi(a) < H->botCount ? player_soldier(H->bots[atoi(a)]) : (char *)strtoull(a, NULL, 16);
        if ((w[0] == 'a' || w[0] == 'b') && root) snap_take(w[0] - 'a', root); else bot_log("snap a|b <addr | bot#>");
    }
    else if (!strcmp(verb, "snapfind")) { float v = 0, tol = 0.002f; char w[4] = "b"; sscanf(rest, "%f %f %3s", &v, &tol, w); snap_find(v, tol, w[0] == 'a' ? 0 : 1); }
    else if (!strcmp(verb, "hunt")) {   // hunt <bot#> <player|off>
        int b = -1; char w[24] = ""; sscanf(rest, "%d %23[^\n]", &b, w);   // (names with spaces: "[BOT] Engineer RU")
        if (b >= 0 && b < H->botCount) { snprintf(g_hunt[b], 24, "%s", strcmp(w, "off") ? w : ""); DRIVE(b)->manual = 0; bot_log("hunt: bot %d -> %s", b, g_hunt[b][0] ? g_hunt[b] : "off"); }
    }
    else if (!strcmp(verb, "board")) {   // board <bot#> [player] - into that player's vehicle, else the nearest one
        int b = -1; char w[40] = ""; sscanf(rest, "%d %39s", &b, w);
        char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL;
        if (!so) bot_log("board <bot#> [player] (a live bot)");
        else {
            char *veh = NULL, *tp = w[0] ? find_player_by_name(w) : NULL;
            if (tp) veh = player_vehicle(tp);
            if (!veh) veh = ((NearestVeh_t)EXE(RVA_NEAREST_VEHICLE))(so);
            bot_log("board: bot %d -> vehicle %p (vt +%llx)%s", b, veh, veh ? (unsigned long long)(rd64(veh) - (uint64_t)H->exeBase) : 0ull, tp ? " (the player's)" : " (nearest)");
            if (veh) bot_board(b, veh);
        }
    }
    else if (!strcmp(verb, "vehof")) {   // vehof <player>: what it is in
        char *tp = find_player_by_name(rest);
        if (!tp) bot_log("vehof: no player '%s'", rest);
        else { char *so = player_soldier(tp), *veh = player_vehicle(tp);
            bot_log("vehof: %s ctrl %p soldier %p seat %u vehicle %p (vt +%llx) nearest-to-soldier %p", rest, player_ctrl(tp), so, rd32(tp + 0x14e0), veh,
                    veh ? (unsigned long long)(rd64(veh) - (uint64_t)H->exeBase) : 0ull, so ? ((NearestVeh_t)EXE(RVA_NEAREST_VEHICLE))(so) : NULL); }
    }
    else if (!strcmp(verb, "addf")) {   // addf <delta> <hex addr> ... - add delta to the float at each address (same frame)
        const char *q = rest; float dv = 0; int used = 0;
        if (sscanf(q, "%f%n", &dv, &used) == 1) { q += used;
            unsigned long long ad; while (sscanf(q, "%llx%n", &ad, &used) == 1) { q += used; float *f = (float *)ad; float o;
                if (safe_read(f, &o, 4)) { *f = o + dv; bot_log("addf: %llx %.3f -> %.3f", ad, o, o + dv); } } }
        for (int b = 0; b < H->botCount; b++) if (b == 1) g_trace[b] = H->frame + 40;
    }
    else if (!strcmp(verb, "bring")) {   // bring <bot#> <player> [metres]: put the bot's soldier next to that player (test helper)
        int b = -1; char w[40] = ""; float off = 3; sscanf(rest, "%d %39s %f", &b, w, &off);
        for (char *c = w; *c; c++) if (*c == '|') *c = ' ';   // ("[BOT]|Engineer|RU" for a name with spaces)
        char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL, *tp = find_player_by_name(w), *ts = tp ? player_soldier(tp) : NULL;
        float *q = so ? soldier_phys_pos(so) : NULL, t[3];
        if (q && ts && safe_read(ts + OFF_SOLDIER_POS, t, 12)) { q[0] = t[0] + off; q[1] = t[1] + 1.0f; q[2] = t[2]; bot_log("bring: bot %d next to %s", b, w); }
        else bot_log("bring <bot#> <player> [metres]");
    }
    else if (!strcmp(verb, "phys")) {   // phys <hex soldier>: its position copies (a dead one too - the ragdoll?)
        char *so = (char *)strtoull(rest, NULL, 16); float *q = so ? soldier_phys_pos(so) : NULL, t[3] = {0, 0, 0};
        if (so) safe_read(so + OFF_SOLDIER_POS, t, 12);
        bot_log("phys %p: soldier %.2f %.2f %.2f, physics %s %.2f %.2f %.2f", so, t[0], t[1], t[2], q ? "" : "(none)", q ? q[0] : 0, q ? q[1] : 0, q ? q[2] : 0);
    }
    else if (!strcmp(verb, "ragwatch")) { g_ragWatch = !strcmp(rest, "on"); bot_log("ragwatch %s", g_ragWatch ? "on" : "off"); }
    else if (!strcmp(verb, "hp")) {   // hp: each player's [soldier +0x1f0] object and its +0x20 / +0x24 floats (health research)
        char *pl[128]; int n = all_players(pl, 128);
        for (int k = 0; k < n; k++) { char nm[40], *so = player_soldier(pl[k]), *o = so ? (char *)rd64(so + 0x1f0) : NULL; float h[2] = {0, 0};
            if (o) safe_read(o + 0x20, h, 8);
            bot_log("  %-18s soldier %p +1f0 %p: %.1f / %.1f", player_name(pl[k], nm, sizeof nm), so, o, h[0], h[1]); }
    }
    else if (!strcmp(verb, "radio")) {   // radio <bot#> <type>: the bot says that order (12 thank you, 3 need ammo, 1 need medic ...)
        int b = -1; unsigned t = 0; char w[40] = ""; sscanf(rest, "%d %u %39s", &b, &t, w);   // [player it is said to]
        char *to = w[0] ? find_player_by_name(w) : NULL; int n = 0;
        if (w[0] && b >= 0 && b < H->botCount)   // also the receivers (the handler 0x29f290 does both)
            for (int k = 0; k < g_radioN; k++) if (rd64(g_radio[k]) == (uint64_t)EXE(VT_RADIO_RECEIVER)) { ((RadioSet_t)EXE(RVA_RADIO_SET))(g_radio[k], H->bots[b], t); n++; }
        bot_log("radio: bot %d says type %u to %s: %s (%d receivers)", b, t, to ? w : "-", bot_say_to(b, t, to) ? "ok" : "no voice object", n);
    }
    else if (!strcmp(verb, "mat")) {   // mat <player>: the hit record of a ray down at its feet (ground material research)
        char *tp = find_player_by_name(rest), *ts = tp ? player_soldier(tp) : NULL; float q[3], a[3], b[3], h[3], nr[3];
        if (ts && safe_read(ts + OFF_SOLDIER_POS, q, 12)) {
            a[0] = b[0] = q[0]; a[2] = b[2] = q[2]; a[1] = q[1] + 1.0f; b[1] = q[1] - 1.5f;
            int k = ray_hit(a, b, h, nr); unsigned *w = (unsigned *)&g_lastHit;
            bot_log("mat %s: %d hit(s) y %.2f n %.2f | %08x %08x %08x %08x | %08x %08x %08x %08x", rest, k, h[1], nr[1], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
            char *body = (char *)g_lastHit.body; if (body) { uint64_t m[6]; if (safe_read(body, m, sizeof m)) bot_log("  body %p: vt +%llx %llx %llx %llx", body, (unsigned long long)(m[0] - (uint64_t)H->exeBase), (unsigned long long)m[1], (unsigned long long)m[2], (unsigned long long)m[3]); }
        }
    }
    else if (!strcmp(verb, "mapdump")) cmd_mapdump();
    else if (!strcmp(verb, "tick")) bot_log("tick: frame %u at %lu ms", H->frame, GetTickCount());
    else if (!strcmp(verb, "squad")) { int b = -1, q = 0; sscanf(rest, "%d %d", &b, &q); if (b >= 0 && b < H->botCount) bot_log("squad: bot %d -> squad %d: %s", b, q, set_squad(H->bots[b], q) ? "ok" : "FAILED"); }
    else if (!strcmp(verb, "intcmp")) {   // intcmp <hex player A> <int a> <hex player B> <int b>: player offsets where A holds a and B holds b
        unsigned long long A = 0, B = 0; int va = 0, vb = 0; sscanf(rest, "%llx %d %llx %d", &A, &va, &B, &vb);
        static int ma[0x3000 / 4], mb[0x3000 / 4]; int shown = 0;
        if (safe_read((void *)A, ma, sizeof ma) && safe_read((void *)B, mb, sizeof mb))
            for (int o = 0; o < 0x3000 / 4 && shown < 30; o++) if (ma[o] == va && mb[o] == vb) { bot_log("  +%x", o * 4); shown++; }
        bot_log("intcmp: %d", shown);
    }
    else if (!strcmp(verb, "nearveh")) {   // each bot: the engine's nearest enterable vehicle (0xbcb8c0)
        int c = 0;
        for (int i = 0; i < H->botCount; i++) { char *so = player_soldier(H->bots[i]); char *v = so ? ((NearestVeh_t)EXE(RVA_NEAREST_VEHICLE))(so) : NULL;
            if (v && c++ < 12) { char nm[40]; float *q = soldier_phys_pos(v); bot_log("  %s: %p vt +%llx at %.0f %.0f", player_name(H->bots[i], nm, sizeof nm), v, (unsigned long long)(rd64(v) - (uint64_t)H->exeBase), q ? q[0] : 0, q ? q[2] : 0); } }
        bot_log("nearveh: %d bot(s) next to a vehicle", c);
    }
    else if (!strcmp(verb, "findvec")) {   // findvec <hex obj> <x> <y> <z> <tol>: float triples near (x, y, z) in obj (0x3000) and 1 level down (0x800)
        unsigned long long r = 0; float x = 0, y = 0, z = 0, tol = 10; sscanf(rest, "%llx %f %f %f %f", &r, &x, &y, &z, &tol);
        static unsigned char m1[0x3000], m2[0x800]; int shown = 0;
        if (r && safe_read((void *)r, m1, sizeof m1)) {
            for (int o = 0; o + 12 <= (int)sizeof m1 && shown < 30; o += 4) { float *f = (float *)(m1 + o); if (fabsf(f[0] - x) < tol && fabsf(f[1] - y) < tol && fabsf(f[2] - z) < tol) { bot_log("  obj +%x: %.2f %.2f %.2f", o, f[0], f[1], f[2]); shown++; } }
            for (int o = 0; o + 8 <= (int)sizeof m1 && shown < 30; o += 8) {
                uint64_t v = *(uint64_t *)(m1 + o);
                if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7) || !safe_read((void *)v, m2, sizeof m2)) continue;
                for (int q = 0; q + 12 <= (int)sizeof m2 && shown < 30; q += 4) { float *f = (float *)(m2 + q); if (fabsf(f[0] - x) < tol && fabsf(f[1] - y) < tol && fabsf(f[2] - z) < tol) { bot_log("  [obj +%x] = %llx, +%x: %.2f %.2f %.2f", o, (unsigned long long)v, q, f[0], f[1], f[2]); shown++; } }
            }
        }
        bot_log("findvec: %d", shown);
    }
    else if (!strcmp(verb, "findstr")) {   // findstr <hex obj> <text>: char* pointers to strings containing text, 2 levels down (0x400 each)
        unsigned long long r = 0; char txt[40] = ""; sscanf(rest, "%llx %39s", &r, txt); int shown = 0;
        static uint64_t m1[0x400 / 8], m2[0x400 / 8];
        if (r && safe_read((void *)r, m1, sizeof m1))
            for (int o = 0; o < 0x400 / 8 && shown < 20; o++) {
                for (int lvl = 0; lvl < 2; lvl++) {
                    uint64_t base = lvl ? m1[o] : r; if (lvl && (base < 0x10000ull || base > 0x7ff000000000ull || (base & 7))) break;
                    if (lvl && !safe_read((void *)base, m2, sizeof m2)) break;
                    uint64_t *mm = lvl ? m2 : m1;
                    for (int q = 0; q < 0x400 / 8 && shown < 20; q++) {
                        if (!lvl && q != o) continue;
                        uint64_t sp = mm[q]; char str[96] = "";
                        if (sp < 0x10000 || sp > 0x7ff000000000ull || !safe_read((void *)sp, str, 95)) continue;
                        str[95] = 0; if (!strstr(str, txt)) continue;
                        bot_log("  %s+%03x%s +%03x: %s", lvl ? "[obj " : "obj ", o * 8, lvl ? "]" : "", lvl ? q * 8 : 0, str); shown++;
                    }
                }
            }
        bot_log("findstr: %d", shown);
    }
    else if (!strcmp(verb, "vehname")) {   // vehname <hex vehicle>: name-like strings 1-2 levels in (+0x10 / +0x18 of pointed objects)
        unsigned long long r = 0; sscanf(rest, "%llx", &r); int shown = 0;
        static uint64_t m1[0x800 / 8];
        if (r && safe_read((void *)r, m1, sizeof m1))
            for (int o = 0; o < 0x800 / 8 && shown < 25; o++) {
                uint64_t v = m1[o];
                if (v < 0x10000ull || v > 0x7ff000000000ull || (v & 7)) continue;
                for (int f = 0x8; f <= 0x20; f += 8) {
                    uint64_t sp = rd64((void *)(v + f)); char str[80] = "";
                    if (sp < 0x10000 || !safe_read((void *)sp, str, 79)) continue;
                    str[79] = 0; int good = strlen(str) > 5 && strchr(str, '/'); for (char *c = str; *c && good; c++) if (*c < 32 || *c > 126) good = 0;
                    if (good) { bot_log("  +%03x -> %llx +%x: %s", o * 8, (unsigned long long)v, f, str); shown++; }
                }
            }
        bot_log("vehname: %d", shown);
    }
    else if (!strcmp(verb, "vstate")) {   // vstate <hex vehicle>: position, heading (deg, atan2 of forward x, z), speed since last call
        unsigned long long v = 0; sscanf(rest, "%llx", &v); float m[16]; static float last[3]; static unsigned lastAt;
        if (v && vehicle_transform((char *)v, m)) {
            float dt = (H->frame - lastAt) / 60.0f, sp = lastAt && dt > 0 ? sqrtf((m[12] - last[0]) * (m[12] - last[0]) + (m[14] - last[2]) * (m[14] - last[2])) / dt : 0;
            bot_log("vstate: at %.1f %.1f %.1f heading %.0f fwd(%.2f %.2f %.2f) up(%.2f %.2f %.2f) speed %.1f", m[12], m[13], m[14], atan2f(m[8], m[10]) * 57.2958f, m[8], m[9], m[10], m[4], m[5], m[6], sp);
            last[0] = m[12]; last[1] = m[13]; last[2] = m[14]; lastAt = H->frame;
        }
    }
    else if (!strcmp(verb, "vhpvt")) {   // vhpvt: the health component vtables of a few vehicles (+0xe8 = health getter)
        for (int k = 0; k < g_vregN && k < 12; k++) { char nm[48]; char *o = (char *)rd64(g_vreg[k] + 0x1f0); uint64_t vt = o ? rd64(o) : 0;
            bot_log("  %-10s comp %p vt +%llx  vt+0xe8 -> +%llx", vehicle_name(g_vreg[k], nm, sizeof nm), o, vt ? (unsigned long long)(vt - (uint64_t)H->exeBase) : 0ull, vt ? (unsigned long long)(rd64((void *)(vt + 0xe8)) - (uint64_t)H->exeBase) : 0ull); }
    }
    else if (!strcmp(verb, "vhpscan")) {   // vhpscan: floats 10..5000 in [v+0x1f0] (0x200) for the first few vehicles of each name
        char seen[40][24]; int ns = 0;
        for (int k = 0; k < g_vregN; k++) { char nm[48]; vehicle_name(g_vreg[k], nm, sizeof nm); int dup = 0;
            for (int q = 0; q < ns; q++) if (!strcmp(seen[q], nm)) dup = 1;
            if (dup || ns >= 8) continue; snprintf(seen[ns++], 24, "%s", nm);
            char *o = (char *)rd64(g_vreg[k] + 0x1f0); float f[128]; char line[600]; int len = 0;
            if (!o || !safe_read(o, f, sizeof f)) continue;
            for (int q = 0; q < 128; q++) if (f[q] >= 10.0f && f[q] <= 5000.0f && len < 560) len += snprintf(line + len, sizeof line - len, " +%x=%.0f", q * 4, f[q]);
            bot_log("  %-10s %s", nm, line); }
    }
    else if (!strcmp(verb, "vhp")) {   // vhp: each vehicle's [v+0x1f0] +0x20 / +0x24 (health research)
        for (int k = 0; k < g_vregN && k < 40; k++) { char nm[48]; char *o = (char *)rd64(g_vreg[k] + 0x1f0); float h[2] = {0, 0}; if (o) safe_read(o + 0x20, h, 8);
            bot_log("  %-12s %p +1f0 %p: %.1f / %.1f  speed %.1f", vehicle_name(g_vreg[k], nm, sizeof nm), g_vreg[k], o, h[0], h[1], vehicle_speed(g_vreg[k])); }
    }
    else if (!strcmp(verb, "vlist")) {   // the registry: every vehicle, name, position, who is in it
        char *pl[128]; int n = all_players(pl, 128);
        for (int k = 0; k < g_vregN && k < 120; k++) {
            char nm[48], who[40] = "-"; float q[3] = {0}; vehicle_pos(g_vreg[k], q);
            for (int j = 0; j < n; j++) if (player_vehicle(pl[j]) == g_vreg[k]) player_name(pl[j], who, sizeof who);
            bot_log("  %p %-14s at %6.0f %5.0f %6.0f  %3.0f%%  %s", g_vreg[k], vehicle_name(g_vreg[k], nm, sizeof nm), q[0], q[1], q[2], vehicle_health_frac(g_vreg[k]) * 100.0f, who);
        }
        bot_log("vlist: %d", g_vregN);
    }
    else if (!strcmp(verb, "vehall")) {   // vehall [radius]: the query from every bot, distinct vehicles
        float r = 300; sscanf(rest, "%f", &r); g_vlRadius = r;
        static char *all[512]; int na = 0;
        for (int b = 0; b < H->botCount; b++) {
            if (!player_soldier(H->bots[b])) continue;
            g_vlFrom = b; static char *v[256]; int n = vehicle_list(v, 256);
            for (int k = 0; k < n; k++) { int have = 0; for (int q = 0; q < na; q++) if (all[q] == v[k]) have = 1; if (!have && na < 512) all[na++] = v[k]; }
        }
        g_vlFrom = -1;
        for (int k = 0; k < na && k < 80; k++) { float q[3] = {0}; vehicle_pos(all[k], q); bot_log("  %p vt +%llx at %.0f %.0f %.0f", all[k], (unsigned long long)(rd64(all[k]) - (uint64_t)H->exeBase), q[0], q[1], q[2]); }
        bot_log("vehall: %d distinct vehicle(s)", na);
    }
    else if (!strcmp(verb, "vehicles")) {   // vehicles [radius] [from bot#]
        float r = 8000; int fb = -1; sscanf(rest, "%f %d", &r, &fb); g_vlRadius = r; g_vlFrom = fb;
        static char *v[256]; int n = vehicle_list(v, 256);
        for (int k = 0; k < n && k < 60; k++) { float *q = soldier_phys_pos(v[k]);
            bot_log("  %p vt +%llx phys %s %.0f %.0f %.0f", v[k], (unsigned long long)(rd64(v[k]) - (uint64_t)H->exeBase), q ? "" : "(none)", q ? q[0] : 0, q ? q[1] : 0, q ? q[2] : 0); }
        bot_log("vehicles: %d", n);
    }
    else if (!strcmp(verb, "inveh")) {   // who is in a vehicle
        char *pl[128]; int n = all_players(pl, 128), c = 0;
        for (int k = 0; k < n; k++) { char *v = player_vehicle(pl[k]); if (v) { char nm[40]; float q[3] = {0}; vehicle_pos(v, q); bot_log("  %s in %p seat %u at %.0f %.0f %.0f", player_name(pl[k], nm, sizeof nm), v, rd32(pl[k] + 0x14e0), q[0], q[1], q[2]); c++; } }
        bot_log("inveh: %d", c);
    }
    else if (!strcmp(verb, "vehhold")) { g_vehHold = atoi(rest); bot_log("vehhold %d", g_vehHold); }
    else if (!strcmp(verb, "boardveh")) {   // boardveh <bot#> <hex vehicle>
        int b = -1; unsigned long long v = 0; sscanf(rest, "%d %llx", &b, &v);
        if (b >= 0 && b < H->botCount && v) bot_board(b, (char *)v);
    }
    else if (!strcmp(verb, "perf")) { g_perf = atoi(rest); g_perfN = 0; memset(g_perfSum, 0, sizeof g_perfSum); memset(g_perfMax, 0, sizeof g_perfMax); bot_log("perf %d", g_perf); }
    else if (!strcmp(verb, "rostermode")) {   // rostermode <US role|normal> [<RU role>] - medic engineer support recon pilot
        char a[16] = "", b2[16] = ""; int n = sscanf(rest, "%15s %15s", a, b2);
        for (int t = 1; t <= 2; t++) {
            const char *w = t == 1 || n < 2 ? a : b2; int r = 0;
            for (int k = 0; k < 5; k++) if (!_stricmp(w, kRoleNames[k])) r = k + 1;
            ROSTER_ROLE(t) = r;
        }
        bot_log("rostermode: US %s, RU %s", roster_role(1) >= 0 ? kRoleNames[roster_role(1)] : "the mix", roster_role(2) >= 0 ? kRoleNames[roster_role(2)] : "the mix");
    }
    else if (!strcmp(verb, "ride")) { int b = atoi(rest); if (b >= 0 && b < H->botCount) ride_request(H->bots[b]); }   // ride <bot#>: as if it called "Need a ride"
    else if (!strcmp(verb, "pilottest")) { g_pilotTest = atoi(rest); bot_log("pilottest %d", g_pilotTest); }
    else if (!strcmp(verb, "navtest")) {   // navtest x y z x y z: a route between two points on the live grid (stair table included), its waypoints
        float a3[3], b3[3], out[96 * 3];
        if (sscanf(rest, "%f %f %f %f %f %f", &a3[0], &a3[1], &a3[2], &b3[0], &b3[1], &b3[2]) != 6 || !g_nav || g_navBuilding) bot_log("navtest x y z x y z (grid ready)");
        else { int n = nav_find_path(g_nav, nav_ray, a3[0], a3[1], a3[2], b3[0], b3[1], b3[2], out, 96); char line[700]; int o = snprintf(line, sizeof line, "navtest: %d waypoint(s)%s%s:", n, n ? "" : " - ", n ? "" : nav_last_error());
               for (int q = 0; q < n && o < 650; q++) o += snprintf(line + o, sizeof line - o, " (%.1f %.1f %.1f)", out[q * 3], out[q * 3 + 1], out[q * 3 + 2]); bot_log("%s", line); }
    }
    else if (!strcmp(verb, "rushatt")) { int t = atoi(rest); if (t == 1 || t == 2) { g_rushAtt = t; g_rushAttCOk = 0; } bot_log("rush: team %d attacks (console)", g_rushAtt); }
    else if (!strcmp(verb, "rayseg")) {   // rayseg x0 y0 z0 x1 y1 z1 [mask]: the nearest hit between two points (grid research)
        float a2[3] = {0}, b2[3] = {0}, h[3] = {0}, nr[3] = {0}; int m = 8;
        sscanf(rest, "%f %f %f %f %f %f %d", &a2[0], &a2[1], &a2[2], &b2[0], &b2[1], &b2[2], &m);
        int km = g_rayMask; g_rayMask = m; int n = ray_hit(a2, b2, h, nr); g_rayMask = km;
        bot_log("rayseg: mask %d: %s at %.2f %.2f %.2f n %.2f %.2f %.2f body vt +%llx", m, n > 0 ? "HIT" : "clear", h[0], h[1], h[2], nr[0], nr[1], nr[2],
                n > 0 && g_lastHit.body ? (unsigned long long)(rd64(g_lastHit.body) - (uint64_t)EXE(0)) : 0ULL);
    }
    else if (!strcmp(verb, "rayat")) {   // rayat <x> <y> <z> <len> [mask]: a ray straight down - hit, body vtable, material
        float x = 0, y = 0, z = 0, len = 50; int m = 8; sscanf(rest, "%f %f %f %f %d", &x, &y, &z, &len, &m);
        int km = g_rayMask; g_rayMask = m; float a2[3] = {x, y, z}, b2[3] = {x, y - len, z}, h[3] = {0}, nr[3] = {0};
        int n = ray_hit(a2, b2, h, nr); g_rayMask = km;
        bot_log("rayat: mask %d: %d hit(s) y %.2f n %.2f body %p vt +%llx mat %08x", m, n, h[1], nr[1], g_lastHit.body,
                g_lastHit.body ? (unsigned long long)(rd64(g_lastHit.body) - (uint64_t)H->exeBase) : 0ull, (unsigned)g_lastHit.mat);
    }
    else if (!strcmp(verb, "flagxf")) {   // each flag: +0x140 and the entity transform read like a vehicle's
        for (int k = 0; k < g_flagN; k++) { float a2[3] = {0}, m[16]; safe_read(g_flag[k] + 0x140, a2, 12); int ok = vehicle_transform(g_flag[k], m);
            bot_log("  #%d %p +140 (%.0f %.0f %.0f) xf %s (%.0f %.0f %.0f) owner %u/%u/%u", k, g_flag[k], a2[0], a2[1], a2[2], ok ? "" : "none", ok ? m[12] : 0, ok ? m[13] : 0, ok ? m[14] : 0,
                    rd32(g_flag[k] + 0x118), rd32(g_flag[k] + 0x11c), rd32(g_flag[k] + 0x120)); }
    }
    else if (!strcmp(verb, "tp")) {   // tp <bot#> <dx> <dy> <dz> - research: move the soldier by writing +0x1100
        int b = -1; float dx = 0, dy = 0, dz = 0; sscanf(rest, "%d %f %f %f", &b, &dx, &dy, &dz);
        char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL;
        float *q = so ? soldier_phys_pos(so) : NULL;
        if (q) { bot_log("tp: bot %d phys %.2f %.2f %.2f (soldier %.2f %.2f %.2f) -> +%.2f %.2f %.2f", b, q[0], q[1], q[2], ((float *)(so + OFF_SOLDIER_POS))[0],
                         ((float *)(so + OFF_SOLDIER_POS))[1], ((float *)(so + OFF_SOLDIER_POS))[2], dx, dy, dz); q[0] += dx; q[1] += dy; q[2] += dz; g_trace[b] = H->frame + 30; }
        else bot_log("tp: no physics character");
    }
    else if (!strcmp(verb, "vault")) {   // vault <bot#>: check the obstacle in front and vault it now
        int b = atoi(rest); char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL; float pos[3], yw;
        if (so && safe_read(so + OFF_SOLDIER_POS, pos, 12) && safe_read(so + OFF_SOLDIER_YAW, &yw, 4)) {
            char *tp = DRIVE(b)->mode == 2 ? find_player_by_name(DRIVE(b)->follow) : NULL, *ts = tp ? player_soldier(tp) : NULL; float tq[3];
            if (ts && safe_read(ts + OFF_SOLDIER_POS, tq, 12)) yw = atan2f(tq[0] - pos[0], tq[2] - pos[2]);   // towards whom it follows
            g_vaVerbose = 1; int okp = vault_plan(b, pos, yw); g_vaVerbose = 0;
            if (!okp) bot_log("vault: bot %d - not vaultable: %s (yaw %.2f)", b, g_vaWhy, yw);
            else { BotDrive *d = DRIVE(b); g_vaAt[b] = H->frame; d->jumpStart = H->frame; d->jumpUntil = H->frame + 12; g_trace[b] = H->frame + 60;
                   bot_log("vault: bot %d %.2f %.2f %.2f -> %.2f %.2f %.2f over %.2f", b, pos[0], pos[1], pos[2], g_vaP1[b][0], g_vaP1[b][1], g_vaP1[b][2], g_vaTop[b]); }
        }
    }
    else if (!strcmp(verb, "trace")) { int b = -1, n = 300; sscanf(rest, "%d %d", &b, &n); if (b >= 0 && b < H->botCount) g_trace[b] = H->frame + n; }
    else if (!strcmp(verb, "kitscan")) {   // kitscan <bot#> [filter]: named assets reachable from its kit asset (2 levels, arrays too)
        int b = -1; char flt[32] = ""; sscanf(rest, "%d %31s", &b, flt);
        char *kit = b >= 0 && b < H->botCount ? (char *)rd64(H->bots[b] + 0x948) : NULL; int shown = 0;
        static uint64_t m1[0x600 / 8], m2[0x640 / 8];
        if (kit && safe_read(kit, m1, sizeof m1))
            for (int o = 0; o < 0x600 / 8 && shown < 60; o++) {
                uint64_t v = m1[o];
                if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7) || !safe_read((void *)v, m2, sizeof m2)) continue;
                int cnt = (int)rd32((char *)v - 4); if (cnt <= 0 || cnt > 200) cnt = 0x640 / 8;   // fb arrays keep their count before the data
                for (int q = 0; q < cnt && q < 0x640 / 8 && shown < 60; q++) {
                    uint64_t a1 = m2[q], nm = a1 > 0x10000 && !(a1 & 7) ? rd64((void *)(a1 + 0x10)) : 0; char str[72] = "";
                    if (nm < 0x10000 || !safe_read((void *)nm, str, 71)) { // one more level: an object holding the asset at +0x10/+0x18
                        continue; }
                    str[71] = 0; int good = strlen(str) > 6; for (char *c = str; *c && good; c++) if (*c < 32 || *c > 126) good = 0;
                    if (good && strchr(str, '/') && (!flt[0] || strstr(str, flt))) { bot_log("  kit +%03x [%d] %p %s", o * 8, q, (void *)a1, str); shown++; }
                }
            }
        bot_log("kitscan: %d", shown);
    }
    else if (!strcmp(verb, "inhand")) {   // inhand <bot#>: asset names reachable from the WeaponFiring in its hands (research)
        int b = atoi(rest); char *pl = b >= 0 && b < H->botCount ? H->bots[b] : NULL; int shown = 0;
        for (int k = 0; pl && k < g_wfN; k++) {
            if (H->frame - g_wfAt[k] > 3) continue;
            char *w = (char *)rd64(g_wf[k] + OFF_WF_WEAPON);
            if (!w || (char *)rd64(w + OFF_WEAPON_PLAYER) != pl) continue;
            char *objs[2] = {g_wf[k], w};
            for (int o = 0; o < 2; o++) for (int off = 0; off < 0x800 && shown < 12; off += 8) {
                uint64_t a1 = rd64(objs[o] + off), nm = a1 > 0x10000 ? rd64((void *)(a1 + 0x10)) : 0; char str[64] = "";
                if (nm < 0x10000 || !safe_read((void *)nm, str, 63)) continue;
                str[63] = 0; int good = strlen(str) > 6; for (char *c = str; *c && good; c++) if (*c < 32 || *c > 126) good = 0;
                if (good && strchr(str, '/')) { bot_log("  %s +%03x -> %s", o ? "weapon" : "firing", off, str); shown++; }
            }
        }
        if (pl) {   // the kit's slot items, and whether the weapon in hand refers to one of them
            char *comp = pl + rd32(EXE(0x02610c60));
            for (int e = 0; e < 8; e++) {
                uint64_t as = rd64(comp + 0x10 + e * 0xc0 + 0x10), nn = as ? rd64((void *)(as + 0x10)) : 0; char str[72] = "";
                if (nn) safe_read((void *)nn, str, 71); str[71] = 0;
                int held = 0;
                for (int k = 0; k < g_wfN && as; k++) {
                    if (H->frame - g_wfAt[k] > 3) continue;
                    char *w = (char *)rd64(g_wf[k] + OFF_WF_WEAPON);
                    if (!w || (char *)rd64(w + OFF_WEAPON_PLAYER) != pl) continue;
                    for (int off = 0; off < 0x1000; off += 8) { if (rd64(w + off) == as || rd64(g_wf[k] + off) == as) { held = off + 1; break; } }
                }
                bot_log("  slot entry %d: %p %s%s", e, (void *)as, str, held ? "   <- IN HAND" : "");
            }
        }
        bot_log("inhand: bot %d - %d name(s)", b, shown);
    }
    else if (!strcmp(verb, "press")) {   // press <bot#> <hash hex> [frames]: tap that input on the bot (research - e.g. the spot key aea8fa03)
        int b = -1, fr = 4; unsigned hsh = 0; sscanf(rest, "%d %x %d", &b, &hsh, &fr);
        if (b >= 0 && b < H->botCount && hsh) { g_pressHash[b] = hsh; g_pressUntil[b] = H->frame + fr; char nm[40]; BotDrive *d = DRIVE(b);
            bot_log("press: %s taps %08x for %d frame(s)%s%s", player_name(H->bots[b], nm, sizeof nm), hsh, fr, d->enemy ? " - aiming at " : "", d->enemy ? player_name(d->enemy, nm, sizeof nm) : ""); }
        else bot_log("press <bot#> <hash hex> [frames]");
    }
    else if (!strcmp(verb, "passive")) { int b = -1, on = 1; sscanf(rest, "%d %d", &b, &on); if (b >= 0 && b < H->botCount) { g_passive[b] = (unsigned char)on; DRIVE(b)->enemy = NULL; DRIVE(b)->nact = 0; bot_log("passive: bot %d %s", b, on ? "on" : "off"); } }
    else if (!strcmp(verb, "spotlog")) { g_spotLog = atoi(rest); bot_log("spotlog %d", g_spotLog); }
    else if (!strcmp(verb, "spot")) {   // spot <bot#> [name part]: it spots that enemy, else its current one / the nearest it sees (research)
        int b = atoi(rest); char nm[40], tn2[40], want[40] = ""; sscanf(rest, "%*d %39s", want);
        if (b < 0 || b >= H->botCount) bot_log("spot <bot#>");
        else {
            char *foe = DRIVE(b)->enemy && player_soldier(DRIVE(b)->enemy) ? DRIVE(b)->enemy : NULL, *ms = player_soldier(H->bots[b]); float me[3];
            if (want[0]) { char *pls[128]; int np = all_players(pls, 128); foe = NULL;
                for (int q = 0; q < np && !foe; q++) if (strstr(player_name(pls[q], tn2, sizeof tn2), want) && player_soldier(pls[q])) foe = pls[q];
                if (!foe) { bot_log("spot: no live player named *%s*", want); return; } }
            if (!foe && ms && safe_read(ms + OFF_SOLDIER_POS, me, 12)) {   // (no fight: the nearest enemy it can see)
                char *pls[128]; int np = all_players(pls, 128), team = player_team(H->bots[b]); float bd = 1e30f, eye[3] = {me[0], me[1] + 1.6f, me[2]};
                for (int q = 0; q < np; q++) { char *es = player_team(pls[q]) == 3 - team ? player_soldier(pls[q]) : NULL; float ep[3];
                    if (!es || !safe_read(es + OFF_SOLDIER_POS, ep, 12)) continue;
                    float dd = sqrtf((ep[0] - me[0]) * (ep[0] - me[0]) + (ep[2] - me[2]) * (ep[2] - me[2])), ch[3] = {ep[0], ep[1] + 1.2f, ep[2]};
                    if (dd < bd && can_see(eye, ch, dd)) { bd = dd; foe = pls[q]; } }
            }
            if (!foe) { bot_log("spot: bot %d sees no enemy", b); return; }
            DRIVE(b)->enemy = foe;
            if (!bot_spot(H->bots[b], foe, 1)) bot_log("spot: no spotting component found on %s", player_name(foe, tn2, sizeof tn2));
        }
    }
    else if (!strcmp(verb, "inwatch")) { g_inWatch = strcmp(rest, "off") ? find_player_by_name(rest) : NULL; bot_log("inwatch: %p", g_inWatch); }
    else if (!strcmp(verb, "ammo")) {
        for (int i = 0; i < H->botCount; i++) { int m, r; char nm[40];
            if (player_ammo(H->bots[i], &m, &r)) bot_log("  %s: %d in the magazine, %d reserve%s", player_name(H->bots[i], nm, sizeof nm), m, r, DRIVE(i)->pistol ? " (pistol)" : "");
            else bot_log("  %s: weapon not found", player_name(H->bots[i], nm, sizeof nm)); }
    }
    else if (!strcmp(verb, "findrefx")) {   // findrefx <hex root> <hex target> [bytes]: 2-level search from any object
        unsigned long long r = 0, t = 0; int len = 0x3000; sscanf(rest, "%llx %llx %x", &r, &t, &len); if (len > 0x3000) len = 0x3000;
        static uint64_t m1[0x3000 / 8], m2[0x800 / 8]; int shown = 0;
        if (r && safe_read((void *)r, m1, len))
            for (int o = 0; o < len / 8 && shown < 20; o++) {
                uint64_t v = m1[o];
                if (v == t) { bot_log("  root +%x = target", o * 8); shown++; continue; }
                if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7) || !safe_read((void *)v, m2, sizeof m2)) continue;
                for (int q = 0; q < 0x800 / 8; q++) if (m2[q] == t) { bot_log("  [root +%x] = %llx, +%x = target", o * 8, (unsigned long long)v, q * 8); shown++; }
            }
        bot_log("findrefx %llx in %llx: %d", t, r, shown);
    }
    else if (!strcmp(verb, "findref")) {   // findref <bot#> <hex target>: live 2-level search from the soldier for a pointer to target
        int b = -1; unsigned long long t = 0; sscanf(rest, "%d %llx", &b, &t);
        char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL; int shown = 0;
        static uint64_t m1[0x3000 / 8], m2[0x800 / 8];
        if (so && safe_read(so, m1, sizeof m1))
            for (int o = 0; o < 0x3000 / 8 && shown < 20; o++) {
                uint64_t v = m1[o];
                if (v == t) { bot_log("  soldier +%x = target", o * 8); shown++; continue; }
                if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7) || !safe_read((void *)v, m2, sizeof m2)) continue;
                for (int q = 0; q < 0x800 / 8; q++) if (m2[q] == t) { bot_log("  [soldier +%x] = %llx, +%x = target", o * 8, (unsigned long long)v, q * 8); shown++; }
            }
        bot_log("findref %llx: %d", t, shown);
    }
    else if (!strcmp(verb, "findptr")) {   // findptr <hex value> - where snapshot A holds that pointer (root / child + offset)
        uint64_t v = strtoull(rest, NULL, 16); Snap *A = &g_snap[0]; int shown = 0;
        for (int j = -1; A->mem && j < A->n && shown < 30; j++) {
            unsigned char *a = j < 0 ? A->mem : A->mem + SNAP_ROOT + j * SNAP_CHILD;
            int len = j < 0 ? SNAP_ROOT : SNAP_CHILD;
            for (int o = 0; o + 8 <= len; o += 8) if (*(uint64_t *)(a + o) == v) {
                bot_log("  %s %p +%03x holds it", j < 0 ? "root (soldier)" : "child", j < 0 ? A->root : A->ptr[j], o); shown++;
            }
        }
        bot_log("findptr %llx: %d place(s)", (unsigned long long)v, shown);
    }
    else if (!strcmp(verb, "wfsnap")) {   // wfsnap - copy every WeaponFiring seen; wfdiff - int fields that changed by 1..60 since
        for (int k = 0; k < g_wfN; k++) if (!safe_read(g_wf[k], g_wfSnap[k], 0x400)) memset(g_wfSnap[k], 0, 0x400);
        bot_log("wfsnap: %d WeaponFiring object(s)", g_wfN);
    }
    else if (!strcmp(verb, "wfdiff")) {
        int shown = 0;
        for (int k = 0; k < g_wfN && shown < 40; k++) {
            unsigned char now[0x400];
            if (!safe_read(g_wf[k], now, 0x400)) continue;
            for (int o = 0; o < 0x400; o += 4) {
                int x = *(int *)(g_wfSnap[k] + o), y = *(int *)(now + o);
                if (x == y || x < 0 || x > 1000 || y < 0 || y > 1000 || abs(x - y) > 60) continue;
                bot_log("  wf %p +%03x: %d -> %d", g_wf[k], o, x, y); shown++;
            }
        }
        bot_log("wfdiff: %d change(s) in %d object(s)", shown, g_wfN);
    }
    else if (!strcmp(verb, "snaprise")) {   // snaprise <to value> - int32 fields that rose (by >= 2) to exactly <to value>
        int to = 30; sscanf(rest, "%d", &to);
        Snap *A = &g_snap[0], *B = &g_snap[1]; int shown = 0;
        for (int j = -1; A->mem && B->mem && j < A->n && shown < 40; j++) {
            unsigned char *a = j < 0 ? A->mem : A->mem + SNAP_ROOT + j * SNAP_CHILD, *b = j < 0 ? B->mem : B->mem + SNAP_ROOT + j * SNAP_CHILD;
            int len = j < 0 ? SNAP_ROOT : SNAP_CHILD;
            for (int o = 0; o + 4 <= len; o += 4) {
                int x = *(int *)(a + o), y = *(int *)(b + o);
                if (y != to || x < 0 || x > y - 2) continue;
                bot_log("  %s+%03x (%p): %d -> %d", j < 0 ? "root" : "child", o, (j < 0 ? A->root : A->ptr[j]) + o, x, y); shown++;
            }
        }
        bot_log("snaprise %d: %d hit(s)", to, shown);
    }
    else if (!strcmp(verb, "snapbecame")) {   // snapbecame <int>: int32 fields equal to it in snapshot B but not in A
        int v = atoi(rest); Snap *A = &g_snap[0], *B = &g_snap[1]; int shown = 0;
        for (int j = -1; A->mem && B->mem && j < A->n && shown < 40; j++) {
            unsigned char *a = j < 0 ? A->mem : A->mem + SNAP_ROOT + j * SNAP_CHILD, *b = j < 0 ? B->mem : B->mem + SNAP_ROOT + j * SNAP_CHILD;
            int len = j < 0 ? SNAP_ROOT : SNAP_CHILD;
            for (int o = 0; o + 4 <= len; o += 4) if (*(int *)(b + o) == v && *(int *)(a + o) != v) {
                bot_log("  %s %p +%03x: %d -> %d", j < 0 ? "root" : "child", j < 0 ? A->root : A->ptr[j], o, *(int *)(a + o), v); shown++; }
        }
        bot_log("snapbecame %d: %d", v, shown);
    }
    else if (!strcmp(verb, "snapdiffi")) {   // snapdiffi <min drop> <max drop> - int32 fields (0..500) that DROPPED by that much
        int lo = 3, hi = 40; sscanf(rest, "%d %d", &lo, &hi);
        Snap *A = &g_snap[0], *B = &g_snap[1]; int shown = 0;
        for (int j = -1; A->mem && B->mem && j < A->n && shown < 60; j++) {
            unsigned char *a = j < 0 ? A->mem : A->mem + SNAP_ROOT + j * SNAP_CHILD, *b = j < 0 ? B->mem : B->mem + SNAP_ROOT + j * SNAP_CHILD;
            int len = j < 0 ? SNAP_ROOT : SNAP_CHILD;
            for (int o = 0; o + 4 <= len; o += 4) {
                int x = *(int *)(a + o), y = *(int *)(b + o);
                if (x < 0 || x > 500 || y < 0 || x - y < lo || x - y > hi) continue;
                bot_log("  %s+%03x (%p): %d -> %d", j < 0 ? "root" : "child", o, (j < 0 ? A->root : A->ptr[j]) + o, x, y); shown++;
            }
        }
        bot_log("snapdiffi: %d hit(s)", shown);
    }
    else if (!strcmp(verb, "snapdiff")) { float lo = 0.5f, hi = 3.2f; sscanf(rest, "%f %f", &lo, &hi); snap_diff(lo, hi); }
    else if (!strcmp(verb, "sprintscan")) {
        int b = 0; char on[24] = "hq"; sscanf(rest, "%d %23s", &b, on);
        snprintf(g_ssOn, sizeof g_ssOn, "%s", on);
        char *m = (char *)rd64(EXE(0x02bce8d8));
        uint32_t nb = m ? rd32(m + 0x18) : 0, analog = rd32(EXE(0x02bce8e0));
        char **bk = m ? (char **)rd64(m + 0x10) : NULL;
        static const uint32_t skip[] = {0x3ca9660a, 0xd309c1ce, 0x3caf8530, 0x3cb210df, 0x1f860974, 0xa188655c, 0x251695e4,
                                        0x5babcc60, 0x66dded9a, 0x429ba0eb, 0xf7b383e3, 0xbbb7a2c3,    // mapped pseudo actions
                                        0x398de05c, 0x49038def};   // 398de05c detaches the soldier (enter/exit?); 49038def tested: not sprint
        g_ssN = 0;
        for (uint32_t k = 0; bk && k < nb; k++)
            for (char *nd = (char *)rd64(bk + k); nd && g_ssN < 80; nd = (char *)rd64(nd + 8)) {
                uint32_t h = rd32(nd), idx = rd32(nd + 4);
                int known = 0;
                for (unsigned q = 0; q < sizeof skip / sizeof skip[0]; q++) if (skip[q] == h) known = 1;
                if (idx >= analog && !known) g_ssHash[g_ssN++] = h;
            }
        int lim = 0; sscanf(rest, "%*d %*s %d", &lim);
        if (lim > 0 && lim < g_ssN) g_ssN = lim;
        if (b < 0 || b >= H->botCount || !g_ssN) { g_ssK = -1; bot_log("sprintscan <bot#> [hq | squad mate]  (anything else stops a scan)"); }
        else { g_ssBot = b; g_ssK = 0; g_ssAt = H->frame + 1; DRIVE(b)->mode = 0; bot_log("sprintscan: bot %d, %d input(s), ~3.3 s each", b, g_ssN); }
    }
    else if (!strcmp(verb, "aimat") || !strcmp(verb, "look")) {   // aimat <bot#> <player|off> | look <bot#> <pitch rad>
        int b = -1; char w[24] = ""; float pv = 0;
        sscanf(rest, "%d %23s", &b, w);
        if (b < 0 || b >= H->botCount) bot_log("aimat <bot#> <player|off> | look <bot#> <pitch radians>");
        else {
            BotDrive *d = DRIVE(b);
            if (!strcmp(w, "off")) { d->aimOn = 0; d->aimAt[0] = 0; d->turn = 0; bot_log("aim: bot %d off", b); }
            else if (!strcmp(verb, "look")) { sscanf(rest, "%d %f", &b, &pv); d->on = 1; d->aimOn = 1; d->aimAt[0] = 0; d->aimPitch = pv; bot_log("look: bot %d pitch %.2f", b, pv); }
            else { d->on = 1; d->mode = 0; d->fwd = 0; d->aimOn = 1; snprintf(d->aimAt, sizeof d->aimAt, "%s", w); bot_log("aimat: bot %d aims at %s", b, w); }
        }
    }
    else if (!strcmp(verb, "flags")) {   // flags [reset] - capture points seen + position-like float triples inside each
        if (!strcmp(rest, "reset")) { g_flagN = 0; bot_log("flags: forgotten"); }
        char *me = H->botCount ? player_soldier(H->bots[0]) : NULL;
        float ref[3] = {0, 0, 0};
        if (me) safe_read(me + OFF_SOLDIER_POS, ref, 12);
        for (int k = 0; k < g_flagN; k++) {
            unsigned char buf[0x600];
            if (!safe_read(g_flag[k], buf, sizeof buf)) { bot_log("  #%d %p unreadable", k, g_flag[k]); continue; }
            char line[600] = ""; int n = 0;
            for (int o = 0; o + 12 <= (int)sizeof buf && n < 6; o += 4) {
                float *f = (float *)(buf + o);
                if (isfinite(f[0]) && isfinite(f[1]) && isfinite(f[2]) && fabsf(f[0]) > 5 && fabsf(f[2]) > 5 && fabsf(f[0]) < 5000 && fabsf(f[2]) < 5000 &&
                    fabsf(f[1] - ref[1]) < 400 && f[0] != f[2]) {
                    n++; snprintf(line + strlen(line), sizeof line - strlen(line), " +%03x(%.0f %.0f %.0f)", o, f[0], f[1], f[2]);
                }
            }
            bot_log("  #%d %p vt+%llx:%s", k, g_flag[k], (unsigned long long)(rd64(g_flag[k]) - (uint64_t)H->exeBase), line);
        }
    }
    else if (!strcmp(verb, "ray")) {   // ray <bot#> [down|fwd] [length]  /  ray mask <m> <flags>
        int b = 0; char w[8] = "down"; float len = 50;
        if (sscanf(rest, "mask %d %d", &g_rayMask, &g_rayFlags) == 2) bot_log("ray: mask %d flags 0x%x", g_rayMask, g_rayFlags);
        else {
            sscanf(rest, "%d %7s %f", &b, w, &len);
            char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL;
            float p[3], yaw = 0;
            if (!so || !safe_read(so + OFF_SOLDIER_POS, p, 12)) { bot_log("ray: bot %d has no soldier", b); }
            else {
                safe_read(so + OFF_SOLDIER_YAW, &yaw, 4);
                float a[3] = {p[0], p[1] + 1.6f, p[2]}, e[3], h[3], nr[3];
                if (!strcmp(w, "fwd")) { e[0] = a[0] + sinf(yaw) * len; e[1] = a[1]; e[2] = a[2] + cosf(yaw) * len; a[0] += sinf(yaw) * 0.6f; a[2] += cosf(yaw) * 0.6f; }
                else { e[0] = a[0]; e[1] = a[1] - len; e[2] = a[2]; }
                int n = ray_hit(a, e, h, nr);
                if (n) bot_log("ray %s: %d hit(s), nearest %.2f %.2f %.2f (%.2f m) normal %.2f %.2f %.2f", w, n, h[0], h[1], h[2],
                               sqrtf((h[0] - a[0]) * (h[0] - a[0]) + (h[1] - a[1]) * (h[1] - a[1]) + (h[2] - a[2]) * (h[2] - a[2])), nr[0], nr[1], nr[2]);
                else bot_log("ray %s: clear for %.0f m (from %.1f %.1f %.1f)", w, len, a[0], a[1], a[2]);
            }
        }
    }
    else if (!strcmp(verb, "navbuild")) cmd_navbuild(rest);
    else if (!strcmp(verb, "ladderlinks")) { g_ladderLinks = atoi(rest); g_ladderFor = 0; bot_log("ladders: links %s (found again)", g_ladderLinks ? "ON" : "off"); }
    else if (!strcmp(verb, "wfpath")) {   // wfpath <bot#>: 2-level pointer paths from its soldier weapons component ([soldier+0x7f0]) to fresh WeaponFirings
        int b = atoi(rest); char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL, *wc = so ? (char *)rd64(so + 0x7f0) : NULL;
        static uint64_t m1[0x800 / 8], m2[0x800 / 8]; int shown = 0;
        if (!wc || !safe_read(wc, m1, sizeof m1)) { bot_log("wfpath: no weapons component"); }
        else {
            for (int o = 0; o < 0x800 / 8 && shown < 12; o++) {
                uint64_t v = m1[o];
                for (int k = 0; k < g_wfN; k++) if (H->frame - g_wfAt[k] <= 3 && v == (uint64_t)g_wf[k]) { bot_log("wfpath: wc +%x = WF %p (mag %d/%d)", o * 8, g_wf[k], (int)rd32(g_wf[k] + OFF_WF_MAG), (int)rd32(g_wf[k] + OFF_WF_RESERVE)); shown++; }
                if (v < 0x10000000ull || v > 0x7ff000000000ull || (v & 7) || !safe_read((void *)v, m2, sizeof m2)) continue;
                for (int q = 0; q < 0x800 / 8; q++)
                    for (int k = 0; k < g_wfN; k++) if (H->frame - g_wfAt[k] <= 3 && m2[q] == (uint64_t)g_wf[k]) { char tn[64] = "?"; type_name((void *)v, tn, sizeof tn); bot_log("wfpath: [wc +%x] (%s) +%x = WF %p (mag %d/%d)", o * 8, tn, q * 8, g_wf[k], (int)rd32(g_wf[k] + OFF_WF_MAG), (int)rd32(g_wf[k] + OFF_WF_RESERVE)); shown++; }
            }
            bot_log("wfpath: bot %d - %d path(s)", b, shown);
        }
    }
    else if (!strcmp(verb, "wfowners")) {   // wfowners: what the collected WeaponFirings' weapons point to as owner
        char *pls[128]; int n = all_players(pls, 128), fresh = 0, botP = 0, botS = 0, other = 0, nullw = 0;
        for (int k = 0; k < g_wfN; k++) {
            if (H->frame - g_wfAt[k] > 3) continue;
            fresh++;
            char *w = (char *)rd64(g_wf[k] + OFF_WF_WEAPON);
            if (!w) {
                nullw++;
                if (nullw <= 4) {   // where a bot's player / soldier is referenced from it (first 0x400 bytes, one level)
                    char line[300]; int o = snprintf(line, sizeof line, "wfowners: no-weapon wf %p:", g_wf[k]);
                    for (int q = 0; q < 0x80 && o < 280; q++) { uint64_t v = rd64(g_wf[k] + q * 8);
                        for (int z = 0; z < n && v > 0x10000; z++) { uint64_t pp = (uint64_t)pls[z], ss = (uint64_t)player_soldier(pls[z]);
                            if (v >= pp && v < pp + 0x2600) o += snprintf(line + o, sizeof line - o, " +%x=player+%llx", q * 8, (unsigned long long)(v - pp));
                            else if (ss && v >= ss && v < ss + 0x1400) o += snprintf(line + o, sizeof line - o, " +%x=soldier+%llx", q * 8, (unsigned long long)(v - ss)); } }
                    char tn[64] = "?"; type_name(g_wf[k], tn, sizeof tn); o += snprintf(line + o, sizeof line - o, " (%s)", tn);
                    bot_log("%s", line);
                }
                continue;
            }
            uint64_t ow = rd64(w + OFF_WEAPON_PLAYER); int hit = 0;
            for (int q = 0; q < n && !hit; q++) { if (ow == (uint64_t)pls[q]) { botP++; hit = 1; } else if (ow == (uint64_t)player_soldier(pls[q])) { botS++; hit = 1; } }
            if (!hit) { other++; if (other <= 6) {
                char tn[64] = "?", how[80] = "-"; uint64_t dv = ow > 0x10000 && ow < 0x7ff000000000ull ? rd64((void *)ow) : 0;
                if (ow > 0x10000) type_name((void *)ow, tn, sizeof tn);
                for (int q = 0; q < n; q++) { uint64_t pp = (uint64_t)pls[q], ss = (uint64_t)player_soldier(pls[q]);
                    if (ow >= pp && ow < pp + 0x8000) snprintf(how, sizeof how, "player+%llx", (unsigned long long)(ow - pp));
                    else if (ss && ow >= ss && ow < ss + 0x4000) snprintf(how, sizeof how, "soldier+%llx", (unsigned long long)(ow - ss));
                    else if (dv == pp) snprintf(how, sizeof how, "[owner]=player");
                    else if (ss && dv == ss) snprintf(how, sizeof how, "[owner]=soldier"); }
                bot_log("wfowners: wf %p weapon %p owner %llx (%s) %s", g_wf[k], w, (unsigned long long)ow, tn, how); } }
        }
        bot_log("wfowners: %d fresh, owner = player %d, soldier %d, other %d, no weapon %d", fresh, botP, botS, other, nullw);
    }
    else if (!strcmp(verb, "wfammo")) {   // wfammo <bot#>: its WeaponFiring entries (age in frames, mag / reserve) - research
        int b = atoi(rest), mag = -9, res = -9; char *pl = b >= 0 && b < H->botCount ? H->bots[b] : NULL, line[400]; int o = 0;
        if (pl) { int r = player_ammo(pl, &mag, &res); o = snprintf(line, sizeof line, "ammo: bot %d -> %d (%d/%d), wfN %d, enemy %d:", b, r, mag, res, g_wfN, DRIVE(b)->enemy != NULL);
            for (int k = 0; k < g_wfN && o < 380; k++) { char *w = (char *)rd64(g_wf[k] + OFF_WF_WEAPON); if (w && (char *)rd64(w + OFF_WEAPON_PLAYER) == pl) o += snprintf(line + o, sizeof line - o, " [age %u %d/%d]", H->frame - g_wfAt[k], (int)rd32(g_wf[k] + OFF_WF_MAG), (int)rd32(g_wf[k] + OFF_WF_RESERVE)); }
            bot_log("%s", line); }
    }
    else if (!strcmp(verb, "dmgtypes")) { g_dmgTypes = atoi(rest); bot_log("dmgtypes %d", g_dmgTypes); }
    else if (!strcmp(verb, "hwtest")) { if (g_hwAddr) { volatile float *f = (volatile float *)g_hwAddr; float v = *f; *f = v - 1.0f; bot_log("hwtest: wrote %.1f from the game thread (hits %ld)", v - 1.0f, g_hwHits); } else bot_log("hwtest: no hwbp"); }
    else if (!strcmp(verb, "hwbp")) {   // hwbp <bot#> | off
        if (!strcmp(rest, "off")) hw_off();
        else {
            int b = atoi(rest); char *so = b >= 0 && b < H->botCount ? player_soldier(H->bots[b]) : NULL, *hc = so ? (char *)rd64(so + 0x1f0) : NULL;
            if (!hc) bot_log("hwbp <bot#>: no soldier");
            else {
                hw_off();
                if (!g_hwVeh) g_hwVeh = AddVectoredExceptionHandler(1, hw_handler);
                g_hwHits = 0; g_hwAddr = (uint64_t)(hc + 0x20);
                bot_log("hwbp: watching bot %d's health at %llx (%.1f)", b, (unsigned long long)g_hwAddr, *(float *)g_hwAddr);
                hw_apply(g_hwAddr);
            }
        }
    }
    else if (!strcmp(verb, "navcut")) {   // navcut x0 z0 x1 z1: remove-only re-test of the links in an area (BF3), saved
        float x0, z0, x1, z1;
        if (sscanf(rest, "%f %f %f %f", &x0, &z0, &x1, &z1) != 4 || !g_nav || g_navBuilding) bot_log("usage: navcut x0 z0 x1 z1 (nav grid ready)");
        else { int n = nav_cut_blocked_around(g_nav, nav_ray_build, x0, z0, x1, z1); bot_log("navcut: %d blocked link(s) cut in (%.0f..%.0f, %.0f..%.0f)", n, x0, x1, z0, z1); if (n) { nav_save_now(); g_replanAt = H->frame; } }
    }
    else if (!strcmp(verb, "navrepair")) {   // navrepair x z [radius]: fine slope check of the links around a spot (BF3), saved
        float x, z, r = 8.0f, top[3], bot[3], gp[3];
        if (sscanf(rest, "%f %f %f", &x, &z, &r) < 2 || !g_nav || g_navBuilding) bot_log("usage: navrepair x z [radius] (nav grid ready)");
        else {
            top[0] = bot[0] = x; top[2] = bot[2] = z; top[1] = 2500.0f; bot[1] = -300.0f;
            if (!nav_ray_build(top, bot, gp, NULL)) bot_log("navrepair: no ground at (%.1f, %.1f)", x, z);
            else { int n = nav_repair_around(g_nav, nav_ray_build, x, gp[1], z, r, 0, 0); bot_log("navrepair: %d link(s) removed around (%.1f, %.1f), r %.0f m", n, x, z, r); if (n) { nav_save_now(); g_replanAt = H->frame; } }
        }
    }
    else if (!strcmp(verb, "navstat")) {
        if (!g_nav) bot_log("nav: no grid");
        else bot_log("nav: %s %d x %d cells, %s, phase %d, %u rays, %.0f ms", g_navName, g_nav->w, g_nav->h, g_navBuilding ? "BUILDING" : "ready",
                     g_nav->phase, g_nav->raysCast, g_nav->buildMs);
    }
    else if (!strcmp(verb, "sight")) {   // sight <name> <name> - the fight code's line-of-sight test between two players
        char a1[32] = "", a2[32] = ""; sscanf(rest, "%31s %31s", a1, a2);
        char *p1 = find_player_by_name(a1), *p2 = find_player_by_name(a2), *s1 = p1 ? player_soldier(p1) : NULL, *s2 = p2 ? player_soldier(p2) : NULL;
        float m[3], e[3], h[3];
        if (!s1 || !s2 || !safe_read(s1 + OFF_SOLDIER_POS, m, 12) || !safe_read(s2 + OFF_SOLDIER_POS, e, 12)) bot_log("sight: need two live players");
        else {
            float eye[3] = {m[0], m[1] + 1.6f, m[2]}, ch[3] = {e[0], e[1] + 1.2f, e[2]};
            float dx = ch[0] - eye[0], dy = ch[1] - eye[1], dz = ch[2] - eye[2], dd = sqrtf(dx * dx + dy * dy + dz * dz), k = 0.7f / dd;
            float a[3] = {eye[0] + dx * k, eye[1] + dy * k, eye[2] + dz * k};
            int n = ray_hit(a, ch, h, NULL);
            bot_log("sight: %s -> %s %.1f m: %d hit(s)%s first at %.1f m -> %s (teams %d / %d)", a1, a2, dd, n, "",
                    n ? sqrtf((h[0] - eye[0]) * (h[0] - eye[0]) + (h[1] - eye[1]) * (h[1] - eye[1]) + (h[2] - eye[2]) * (h[2] - eye[2])) : 0,
                    can_see(eye, ch, dd) ? "VISIBLE" : "blocked", player_team(p1), player_team(p2));
        }
    }
    else if (!strcmp(verb, "brain")) { if (rest[0]) g_brain = !strcmp(rest, "on") || !strcmp(rest, "1"); bot_log("brain %s", g_brain ? "on" : "off");
        if (g_brain) for (int i = 0; i < H->botCount; i++) { DRIVE(i)->manual = 0; if (DRIVE(i)->mode == 1 || DRIVE(i)->mode == 2) DRIVE(i)->mode = 0; DRIVE(i)->nact = 0; }
        if (!g_brain) for (int i = 0; i < H->botCount; i++) if (DRIVE(i)->mode == 3) { DRIVE(i)->mode = 0; DRIVE(i)->fwd = DRIVE(i)->turn = 0; } }
    else if (!strcmp(verb, "botcount")) {
        if (rest[0]) { WANTED = atoi(rest); save_bot_count(); }
        int tg[3], hu[3]; roster_targets(tg, hu);
        bot_log("botcount: %d wanted, %d now - targets team 1 %d / team 2 %d (humans %d / %d, %d per team)", WANTED, H->botCount, tg[1], tg[2], hu[1], hu[2], team_capacity()); }
    else if (!strcmp(verb, "say")) chat_say("%s", rest);
    else if (!strcmp(verb, "chat")) { char who[64] = "console", t[200] = ""; sscanf(rest, "%63s %199[^\n]", who, t); chat_command(who, t); }
    else if (!strcmp(verb, "class")) {   // class <bot#> <assault|engineer|support|recon|random> - takes effect on its next spawn
        int b = -1; char w[16] = ""; sscanf(rest, "%d %15s", &b, w);
        int c = -1;
        for (int k = 0; k < 4; k++) if (!_stricmp(w, kClassName[k])) c = k;
        if (!_stricmp(w, "random")) c = 255;
        if (b < 0 || b >= H->botCount || c < 0) bot_log("class <bot#> <assault|engineer|support|recon|random>");
        else { BOT_CLASS(b) = (unsigned char)c; bot_log("class: bot %d is now %s (next spawn)", b, c < 4 ? kClassName[c] : "random"); }
    }
    else if (!strcmp(verb, "kits")) {   // kits <team> - the team's kit list (the engine picks one at random for a pseudo bot)
        int team = 1; sscanf(rest, "%d", &team);
        char *ctx = (char *)rd64(EXE(RVA_GAME_CONTEXT)), *lvl = ctx ? ((PlayerGet_t)EXE(RVA_CTX_LEVEL))(ctx) : NULL;
        void *teams = lvl ? (void *)rd64(lvl + OFF_LEVEL_TEAMS) : NULL;
        char *td = teams ? ((PtrInt_t)EXE(RVA_TEAMS_TEAMDATA))(teams, team) : NULL, *kl = td ? (char *)rd64(td + 0x18) : NULL;
        char **arr = kl ? (char **)rd64(kl + 0x28) : NULL;
        int n = arr ? (int)rd32((char *)arr - 4) : 0;
        bot_log("kits team %d: list %p, %d kit(s)", team, kl, n);
        for (int k = 0; k < n && k < 32; k++) {
            char *kit = (char *)rd64(arr + k), str[80] = "";
            uint64_t nm = kit ? rd64(kit + 0x10) : 0;
            if (nm) safe_read((void *)nm, str, 79);
            str[79] = 0;
            bot_log("  #%d %p %s", k, kit, str);
        }
    }
    else if (!strcmp(verb, "kit")) {   // kit <bot#|player name> - the kit component's slot entries (0xc0 each from +0x10): asset names
        char *pl = NULL; int b = -1;
        if (sscanf(rest, "%d", &b) == 1 && b >= 0 && b < H->botCount) pl = H->bots[b]; else pl = find_player_by_name(rest);
        if (!pl) bot_log("kit <bot#|player>");
        else {
            char *comp = pl + rd32(EXE(RVA_KIT_COMP_OFFSET)), nm[40];
            bot_log("kit of %s (kit asset %llx):", player_name(pl, nm, sizeof nm), (unsigned long long)rd64(pl + 0x948));
            for (int k = 0; k < 10; k++) {
                char *e = comp + 0x10 + k * 0xc0, line[300] = "";
                for (int o = 0; o < 0x40; o += 8) {
                    uint64_t a = rd64(e + o);
                    if (a < 0x1000000 || a > 0x7ff000000000ull) continue;
                    uint64_t n = rd64((void *)(a + 0x10));
                    char str[64] = "";
                    if (n > 0x1000000 && n < 0x7ff000000000ull && safe_read((void *)n, str, 63)) {
                        str[63] = 0;
                        int ok = str[0] >= 'A' && str[0] <= 'z';
                        for (int q = 0; str[q] && ok; q++) if (str[q] < 32 || str[q] > 126) ok = 0;
                        if (ok) snprintf(line + strlen(line), sizeof line - strlen(line), " +%02x=%s", o, str);
                    }
                }
                bot_log("  slot entry %d: id %u%s", k, rd32(e + 0x38), line);
            }
        }
    }
    else if (!strcmp(verb, "inject")) {   // inject <bot#> [hex hash] [value]  - hold an extra input on the bot (none = clear)
        int b = -1; unsigned h = 0; float v = 1.0f;
        int n = sscanf(rest, "%d %x %f", &b, &h, &v);
        if (b < 0 || b >= H->botCount) bot_log("inject <bot#> [hash] [value]");
        else if (n < 2) { g_inject[b].n = 0; bot_log("inject: bot %d cleared", b); }
        else { g_inject[b].hash[0] = h; g_inject[b].val[0] = v; g_inject[b].n = 1; bot_log("inject: bot %d input %08x = %.2f", b, h, v); }
    }
    else if (!strcmp(verb, "inmap")) {   // the input-action hash map (hash -> index): [0x2bce8d8] buckets +0x10, count +0x18
        char *m = (char *)rd64(EXE(0x02bce8d8));
        uint32_t nb = m ? rd32(m + 0x18) : 0, analog = rd32(EXE(0x02bce8e0)), total = rd32(EXE(0x02bce8f0));
        char **bk = m ? (char **)rd64(m + 0x10) : NULL;
        bot_log("inmap: %u bucket(s), analog index < %u, all < %u", nb, analog, total);
        for (uint32_t b = 0; bk && b < nb && b < 4096; b++)
            for (char *nd = (char *)rd64(bk + b); nd; nd = (char *)rd64(nd + 8))
                bot_log("  hash %08x -> index %u", rd32(nd), rd32(nd + 4));
    }
    else if (!strcmp(verb, "actscan")) {
        int b = -1, from = 1, to = 19;
        sscanf(rest, "%d %d %d", &b, &from, &to);
        if (b < 0 || b >= H->botCount) { bot_log("actscan <bot#> [from] [to]"); g_scanBot = -1; }
        else { g_scanBot = b; g_scanAct = from; g_scanTo = to; g_scanAt = H->frame + 1; bot_log("actscan: bot %d actions %d..%d, 3 s each", b, from, to); }
    }
    else if (!strcmp(verb, "act")) {    // act <bot#> [idx ...]  - hold these digital actions (1..19); none = release all
        int b = -1, a[5] = {0}, n;
        n = sscanf(rest, "%d %d %d %d %d %d", &b, &a[0], &a[1], &a[2], &a[3], &a[4]);
        if (b < 0 || b >= H->botCount) bot_log("act <bot#> [action 1..19 ...]");
        else {
            BotDrive *d = DRIVE(b);
            d->on = 1; d->nact = n > 1 ? n - 1 : 0; d->manual = 1;
            for (int k = 0; k < d->nact; k++) d->act[k] = a[k];
            bot_log("act: bot %d holds %d action(s) %d %d %d %d %d", b, d->nact, a[0], a[1], a[2], a[3], a[4]);
        }
    }
    else if (!strcmp(verb, "where")) {
        char *pl[128], nm[40];
        int n = all_players(pl, 128);
        for (int i = 0; i < n; i++) {
            char *so = player_soldier(pl[i]);
            float p[3] = {0};
            if (so) safe_read(so + 0x1100, p, 12);
            bot_log("  %-16s team %d %s pos %.1f %.1f %.1f", player_name(pl[i], nm, sizeof nm), player_team(pl[i]), so ? "alive" : "dead ", p[0], p[1], p[2]);
        }
    }
    else if (!strcmp(verb, "sethq")) {   // sethq <team> <hex entity> - set the remembered HQ spawn point by hand
        int t = 0; char a[40] = "";
        if (sscanf(rest, "%d %39s", &t, a) == 2 && (t == 1 || t == 2)) {
            uint64_t e = strtoull(a, NULL, 16);
            LEARNED->spawnEnt[t] = e; LEARNED->spawnVt[t] = rd64((void *)e);
            bot_log("sethq: team %d spawn entity %llx (vt+%llx)", t, (unsigned long long)e, (unsigned long long)(LEARNED->spawnVt[t] - (uint64_t)H->exeBase));
        }
    }
    else if (!strcmp(verb, "step")) { g_step = atoi(rest); bot_log("step %d (bot soldiers %s single-stepped each frame)", g_step, g_step ? "ARE" : "are not"); }
    else if (!strcmp(verb, "moveto")) {   // moveto <team> <player name...> - any player (pseudo players too); kills it so it respawns there
        int t = 0; char nm[64] = "", tmp[40];
        if (sscanf(rest, "%d %63[^\n]", &t, nm) == 2) {
            char *pl[128]; int n = all_players(pl, 128), done = 0;
            for (int i = 0; i < n; i++) {
                if (_stricmp(player_name(pl[i], tmp, sizeof tmp), nm)) continue;
                if (!pl[i][OFF_PLAYER_ONLINE_NAME]) snprintf(pl[i] + OFF_PLAYER_ONLINE_NAME, 0x18, "%s", tmp);
                void *so = player_soldier(pl[i]);
                if (so) ((SoldierKill_t)rd64((void *)(rd64(so) + VT_SOLDIER_KILL)))(so, 1);
                bot_log("moveto: %s -> team %d (%s)%s", tmp, t, set_team(pl[i], t) ? "ok" : "FAILED", so ? ", killed to respawn" : "");
                done = 1;
            }
            if (!done) bot_log("moveto: no player '%s'", nm);
        } else bot_log("moveto <team> <name>");
    }
    else if (!strcmp(verb, "poke")) {   // poke <hex addr> <hex value> [size 1|4|8]
        char a[40] = "", v[40] = "";
        int sz = 4;
        if (sscanf(rest, "%39s %39s %d", a, v, &sz) >= 2 && (sz == 1 || sz == 4 || sz == 8)) {
            char *p = (char *)strtoull(a, NULL, 16);
            uint64_t val = strtoull(v, NULL, 16), before = 0;
            safe_read(p, &before, sz);
            DWORD old;
            if (VirtualProtect(p, sz, PAGE_READWRITE, &old)) { memcpy(p, &val, sz); VirtualProtect(p, sz, old, &old); }
            bot_log("poke %p (%d bytes): %llx -> %llx", p, sz, (unsigned long long)before, (unsigned long long)val);
        } else bot_log("poke <addr> <value> [1|4|8]");
    }
    else if (!strcmp(verb, "mkinput")) {
        int b = atoi(rest);
        if (b >= 0 && b < H->botCount) bot_log("mkinput: bot %d input %p (vt %llx)", b, bot_make_input(H->bots[b]), (unsigned long long)rd64((void *)rd64((char *)H->bots[b] + OFF_PLAYER_INPUT)));
    }
    else if (!strcmp(verb, "joinmsgs")) {
        int b = atoi(rest);
        if (b >= 0 && b < H->botCount) { player_join_messages(H->bots[b]); bot_log("joinmsgs: sent for bot %d (+0x1584 now %d)", b, (int)(rd32((char *)H->bots[b] + 0x1584) & 0xff)); }
    }
    else if (!strcmp(verb, "dump")) cmd_dump(rest);
    else if (!strcmp(verb, "soldiers")) {
        char *pl[128], nm[40];
        int n = all_players(pl, 128);
        for (int i = 0; i < n; i++) bot_log("  %s player %p soldier %p controlled %llx", player_name(pl[i], nm, sizeof nm), pl[i], player_soldier(pl[i]),
                                            (unsigned long long)rd64(pl[i] + OFF_PLAYER_CONTROLLED));
    }
    else if (!strcmp(verb, "kitmirror")) { g_kitMirror = atoi(rest); bot_log("kitmirror %d", g_kitMirror); }
    else if (!strcmp(verb, "probes")) {
        if (!strcmp(rest, "on")) probes_install();
        else if (!strcmp(rest, "off")) { probes_remove(); bot_log("probes removed"); }
        else if (!strcmp(rest, "quiet")) g_probeVerbose = 0;
        else if (!strcmp(rest, "loud")) { g_probeVerbose = 1; for (int i = 0; i < NPROBES; i++) g_probeCalls[i] = 0; }
        for (int i = 0; i < NPROBES; i++) bot_log("  %-32s %s %ld call(s)", kProbes[i].name, g_probeOn[i] ? "on " : "off", g_probeCalls[i]);
    }
    else if (!strcmp(verb, "team")) {
        int b = -1, t = 0;
        sscanf(rest, "%d %d", &b, &t);
        if (b < 0 || b >= H->botCount) bot_log("team <bot#> <team>");
        else bot_log("team: bot %d -> %d (%s), now %d", b, t, set_team(H->bots[b], t) ? "ok" : "FAILED", player_team(H->bots[b]));
    }
    else if (!strcmp(verb, "pm")) { char a[40]; snprintf(a, sizeof a, "%p 200", player_manager()); bot_log("pm = %p", player_manager()); cmd_peek(a); }
    else bot_log("commands: players | addp [name] [team] (engine-made, has a body) | add [name] [team] | team <bot#> <team> | spawn <bot#> | kill <bot#> | kitmirror 0|1 | probes [on|off|quiet|loud] | peek <addr|+rva> [len] | pm | reload | unload");
}

__declspec(dllexport) void botmod_command(char *line);
__declspec(dllexport) int botmod_init(BotModHost *host)
{
    H = host;
    g_step = 0;   // engine-made (pseudo) bots are single-stepped by their manager; "step 1" only for hand-made test bots
    if (host->version != BOTMOD_HOST_VERSION) { host->log("core: host version %d != %d - restart the server", host->version, BOTMOD_HOST_VERSION); return 0; }
    uint64_t vt = rd64(H->exeBase + RVA_PLAYER_VTABLE);
    for (int i = 0; i < H->botCount; i++) {   // bots made by an older core: give them the RCON / scoreboard name
        char *b = H->bots[i], nm[32];
        if (!b[OFF_PLAYER_ONLINE_NAME]) snprintf(b + OFF_PLAYER_ONLINE_NAME, 0x18, "%s", player_name(b, nm, sizeof nm));
    }
    probes_install();
    pseudo_settings();
    nav_set_max_expanded(250000);   // (400k: one unreachable goal held a tick for 390 ms; the longest real routes tonight took ~200k)
    nav_set_hit_classifier(nav_hit_class);
    chat_start(H->log);
    load_bot_count();
    {   // BotMod\startup_<port>.txt: console commands run at every core start (BF3)
        char dir[MAX_PATH], path[MAX_PATH + 40], line[256];
        GetModuleFileNameA(NULL, dir, sizeof dir); *strrchr(dir, 92) = 0; char *up = strrchr(dir, 92); if (up) *up = 0;
        snprintf(path, sizeof path, "%s%cBotMod%cstartup_%d.txt", dir, 92, 92, H->gamePort);
        FILE *f = fopen(path, "r");
        if (f) { while (fgets(line, sizeof line, f)) { line[strcspn(line, "\r\n")] = 0; if (line[0] && line[0] != '#') { bot_log("startup: %s", line); botmod_command(line); } } fclose(f); }
    }   // BF4 maps are big: 60000 (BF3 default) ran out on 450 m routes
    if (!LEARNED->level) LEARNED->level = current_level();   // spawn points learned by an older core: this level
    bot_log("core gen %d (BF4 port, early): exe %p, pm %p, ServerPlayer vtable slot0 %llx, %d bot(s) kept", CORE_GEN, H->exeBase,
            H->playerManager, (unsigned long long)vt, H->botCount);
    return 1;
}

// ---- Single-stepping bot soldiers (what the engine's PseudoPlayer update 0x264c70 does for its test bots) ----
// ctrl = [player+0x14e8] (soldier or vehicle); if ctrl->canSingleStep (vt+0x268): player dt (0xbd9210), ctrl->singleStep(entry)
#define OFF_PLAYER_ENTRY       0x14e0      // u32 entry (seat) index of the controllable
#define OFF_PLAYER_CTRL        0x14e8      // controllable being driven (soldier / vehicle)
#define RVA_PLAYER_SET_DT      0x00bd9210  // ServerPlayer: hand the frame dt to its input (xmm1)
#define VT_CTRL_CAN_STEP       0x268
#define VT_CTRL_SINGLE_STEP    0x270
typedef unsigned char (*CtrlBool_t)(void *c);
typedef void (*CtrlStep_t)(void *c, unsigned entry);
typedef void (*PlayerDt_t)(void *pl, float dt);
static unsigned g_stepped, g_stepRefused;
static void step_bots(void)
{
    if (H->frame % 600 == 0) { bot_log("step: %u single step(s), %u refused (canSingleStep false) in the last 10 s", g_stepped, g_stepRefused); g_stepped = g_stepRefused = 0; }
    for (int i = 0; i < H->botCount; i++) {
        char *pl = H->bots[i];
        void *c = (void *)rd64(pl + OFF_PLAYER_CTRL);
        if (!c || !rd64(pl + OFF_PLAYER_INPUT)) continue;
        uint64_t vt = rd64(c);
        if (!vt) continue;
        if (!((CtrlBool_t)rd64((void *)(vt + VT_CTRL_CAN_STEP)))(c)) { g_stepRefused++; continue; }
        g_stepped++;
        ((PlayerDt_t)EXE(RVA_PLAYER_SET_DT))(pl, 1.0f / 60.0f);
        ((CtrlStep_t)rd64((void *)(vt + VT_CTRL_SINGLE_STEP)))(c, rd32(pl + OFF_PLAYER_ENTRY));
    }
}

// A bot pointer is only trusted while the player manager still lists it (the engine frees players it removes).
static void prune_bots(void)
{
    char *pl[128];
    int n = all_players(pl, 128);
    for (int i = 0; i < H->botCount; i++) {
        int found = 0;
        for (int k = 0; k < n; k++) if (pl[k] == H->bots[i]) { found = 1; break; }
        if (found) continue;
        bot_log("bot %d (%p) is no longer a player - dropped", i, H->bots[i]);
        for (int k = i; k < H->botCount - 1; k++) { H->bots[k] = H->bots[k + 1]; H->botInput[k] = H->botInput[k + 1]; *DRIVE(k) = *DRIVE(k + 1); BOT_CLASS(k) = BOT_CLASS(k + 1); }
        memset(DRIVE(H->botCount - 1), 0, sizeof(BotDrive));
        H->botCount--; i--;
    }
}

// ---- Perf (BF3 "perf 0|1"): the time of each part of the tick, averaged and the worst, logged every 30 s while on ----
static const char *g_perfName[24];
static double perf_now_ms(void) { LARGE_INTEGER c; if (!g_perfFreq) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_perfFreq = (double)f.QuadPart / 1000.0; } QueryPerformanceCounter(&c); return (double)c.QuadPart / g_perfFreq; }
#define PERF(k, name, call) do { double _t = g_perf ? perf_now_ms() : 0; call; if (g_perf) { double _d = perf_now_ms() - _t; g_perfName[k] = name; g_perfSum[k] += _d; if (_d > g_perfMax[k]) g_perfMax[k] = _d; } } while (0)
static void perf_report(void)
{
    if (!g_perf || ++g_perfN < 30 * 60) return;
    char line[1024]; int o = 0; double tot = 0;
    for (int k = 0; k < 24; k++) if (g_perfName[k]) { tot += g_perfSum[k]; o += snprintf(line + o, sizeof line - o, " %s %.3f/%.1f", g_perfName[k], g_perfSum[k] / g_perfN, g_perfMax[k]); }
    bot_log("perf: %.3f ms a tick (%d bots) -%s", tot / g_perfN, H->botCount, line);
    memset(g_perfSum, 0, sizeof g_perfSum); memset(g_perfMax, 0, sizeof g_perfMax); g_perfN = 0;
}

__declspec(dllexport) void botmod_tick(void)
{
    g_mainTid = GetCurrentThreadId();
    prune_bots();   // every frame, before anything touches a bot
    // No clan tag on bots (BF3 had none - the name carries "[BOT]"): the engine gives its pseudo players "CLAN" when added
    // (0x248fbb) and a random Greek one ("RHO", "TAU") later - Ext +0x31a, char[5]
    for (int i = 0; i < H->botCount; i++) { char *tag = player_ext(H->bots[i]) + OFF_EXT_CLANTAG; if (tag[0]) memset(tag, 0, 5); }
    PERF(16, "vreg", vreg_tick());
    PERF(0, "nav", nav_tick());
    PERF(1, "survey", (survey_tick(), width_survey_tick(), tree_tick()));
    {   char who[64], text[256];
        for (int k = 0; k < 4 && chat_poll(who, sizeof who, text, sizeof text); k++) chat_command(who, text); }
    PERF(2, "botcount", botcount_tick());
    PERF(3, "squad_join", squad_join_tick());
    PERF(4, "vehicle", vehicle_tick());
    PERF(5, "say", say_tick());
    PERF(6, "downed", downed_tick());
    PERF(7, "revive", revive_tick());
    PERF(8, "self_requests", self_requests_tick());
    PERF(9, "gadget", gadget_tick());
    PERF(10, "fall", fall_tick());
    PERF(11, "rocket", rocket_tick());
    PERF(18, "hit", hit_tick());
    PERF(19, "vreact", vehicle_react_tick());
    PERF(20, "misc", (occupant_death_tick(), trapped_tick(), local_objective_tick(), stalemate_tick()));
    PERF(17, "pilot", pilot_tick());
    gunner_tick();
    PERF(21, "squadveh", squad_vehicle_tick());
    PERF(22, "repair", repair_tick());
    PERF(23, "entryguard", (entry_guard_tick(), pickup_tick(), hw_tick(), aim_stats_tick(), rush_tick()));
    PERF(12, "orders", orders_tick());
    PERF(13, "brain", brain_tick());
    PERF(14, "fight", fight_tick());
    actscan_tick();
    sprintscan_tick();
    PERF(15, "drive_bots", drive_bots());
    if (g_step) step_bots();
    perf_report();
}

__declspec(dllexport) void botmod_shutdown(void) { hw_off(); chat_stop(); vscan_stop(); survey_free(); if (g_nav) { nav_free(g_nav); g_nav = NULL; } probes_remove(); bot_log("core: shutdown"); }
