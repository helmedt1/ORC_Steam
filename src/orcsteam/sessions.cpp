// XSession* implementation backed by Steam lobbies.
// Host: every matchmaking session gets a public Steam lobby carrying the XSESSION_INFO and the
// game's search contexts. Client: XSessionSearch lists those lobbies; creating a client session
// for a found host joins its lobby. Party sessions (no matchmaking flag) stay local.
// Async calls complete immediately unless they wait on Steam (search), which completes from the pump.

#define WIN32_LEAN_AND_MEAN
#include "xlive_types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "overrides.h"
#include "steam.h"

static const int kMaxSessions = 16;
static const int kMaxMembers = 16;
static const int kMaxContexts = 8;
static const int kMaxProperties = 16;
static const int kMaxFound = 64;
static const DWORD kMaxSlots = 16;
static const DWORD kSyncSearchTimeoutMs = 8000;
static const char kLobbyTag[] = "orcsteam";
static const char kLobbyVersion[] = "1";

static const DWORD kCreateHost = 0x1;
static const DWORD kCreateUsesMatchmaking = 0x8;
static const DWORD kContextGameType = 0x800A, kContextGameMode = 0x800B;
// Real GFWL added the host's gamertag to every search result; ORC reads it without a null check.
static const DWORD kPropertyHostName = 0x40008109;
static const int kHostNameChars = 32;  // ORC copies at most 0x20 chars

struct XUSER_CONTEXT { DWORD dwContextId; DWORD dwValue; };
struct XUSER_DATA {
    BYTE type;
    union {
        LONG nData;
        LONGLONG i64Data;
        double dblData;
        struct { DWORD cbData; LPWSTR pwszData; } string;
        float fData;
        struct { DWORD cbData; PBYTE pbData; } binary;
        FILETIME ftData;
    };
};
struct XUSER_PROPERTY { DWORD dwPropertyId; XUSER_DATA value; };
struct XSESSION_SEARCHRESULT {
    XSESSION_INFO info;
    DWORD dwOpenPublicSlots, dwOpenPrivateSlots, dwFilledPublicSlots, dwFilledPrivateSlots;
    DWORD cProperties, cContexts;
    XUSER_PROPERTY* pProperties;
    XUSER_CONTEXT* pContexts;
};
static const BYTE kDataInt32 = 1, kDataInt64 = 2, kDataUnicode = 4;

struct Attributes {
    int contextCount, propertyCount;
    XUSER_CONTEXT contexts[kMaxContexts];
    XUSER_PROPERTY properties[kMaxProperties];  // numeric only (INT32/INT64), which is all ORC sets
};

struct Session {
    HANDLE handle;  // a real event handle, so it is unique and closable
    DWORD generation;
    DWORD flags;
    DWORD publicSlots, privateSlots;
    XSESSION_INFO info;
    ULONGLONG nonce;
    bool host;
    bool started;
    int memberCount;
    XUID members[kMaxMembers];
    Attributes attrs;
    uint64 lobby;  // Steam lobby id, 0 if none (yet)
    DWORD lobbyMembersSeen;  // checksum of the lobby's member list, logged when it changes
    uint64 voiceCopiesSet;   // lobby where our member data "ovd" was set
    bool publishPending;     // lobby data must be (re)written once we own the lobby (after a host change)
};

struct FoundLobby { XNKID kid; uint64 lobby; };

struct Search {
    bool active;
    DWORD wantResults;
    DWORD wantType, wantMode;  // 0xFFFFFFFF = any
    DWORD* cbResults;
    XSESSION_SEARCHRESULT_HEADER* results;
    XOVERLAPPED* ov;
    HANDLE syncDone;
    DWORD syncResult;
};

static SRWLOCK g_lock = SRWLOCK_INIT;
static Session g_sessions[kMaxSessions];
static DWORD g_generation;
static Attributes g_userAttrs;  // what the game set with XUserSetContext/XUserSetProperty
static FoundLobby g_found[kMaxFound];
static Search g_search;

static void Lock() { AcquireSRWLockExclusive(&g_lock); }
static void Unlock() { ReleaseSRWLockExclusive(&g_lock); }

static Session* Find(HANDLE h) {
    if (!h) return nullptr;
    for (Session& s : g_sessions)
        if (s.handle == h) return &s;
    return nullptr;
}

// lobby=friends in orcsteam.ini: hosted games are visible to Steam friends and invitees only
// (they also no longer show up in anyone's in-game search). Default: public.
static int HostedLobbyType() {
    char value[16];
    OrcsteamIniString("lobby", "public", value, sizeof(value));
    return _stricmp(value, "friends") == 0 ? kLobbyFriendsOnly : kLobbyPublic;
}

// Steam rich presence: players in the same lobby are grouped together in the Steam friends list.
// (A "status" text would only show in the friend's "View game info" dialog without the publisher's
// localization tokens, so it is not set.) Must be called without g_lock held.
static void UpdatePresence() {
    static char lastGroup[24], lastSize[8];
    const SteamApi* steam = Steam();
    if (!steam) return;
    uint64 group = 0;
    int players = 0;
    AcquireSRWLockShared(&g_lock);
    for (Session& s : g_sessions) {
        if (!s.handle || !(s.flags & kCreateUsesMatchmaking)) continue;
        if (s.lobby) group = s.lobby;
        if (s.memberCount > players) players = s.memberCount;
    }
    ReleaseSRWLockShared(&g_lock);

    char groupText[24] = "", size[8] = "";
    if (group) {  // we are in a Steam lobby: group with its other members (we count at least ourselves)
        sprintf_s(groupText, "%016llX", group);
        sprintf_s(size, "%d", players > 1 ? players : 1);
    }
    if (strcmp(groupText, lastGroup) || strcmp(size, lastSize)) {
        steam->friends->SetRichPresence("steam_player_group", groupText);  // empty value removes the key
        steam->friends->SetRichPresence("steam_player_group_size", size);
        strcpy_s(lastGroup, groupText);
        strcpy_s(lastSize, size);
        OverrideLog("presence: player group '%s', size %s", groupText, size[0] ? size : "-");
    }
}

static void Random(void* out, size_t n) {
    typedef BOOLEAN(WINAPI * GenRandom)(PVOID, ULONG);  // RtlGenRandom
    static GenRandom gen = (GenRandom)GetProcAddress(LoadLibraryA("advapi32.dll"), "SystemFunction036");
    if (!gen || !gen(out, (ULONG)n)) {
        BYTE* p = (BYTE*)out;
        for (size_t i = 0; i < n; i++) p[i] = (BYTE)(GetTickCount() * 31 + i * 17);
    }
}

static void Hex(const void* data, size_t n, char* out) {
    const BYTE* p = (const BYTE*)data;
    for (size_t i = 0; i < n; i++) sprintf_s(out + i * 2, 3, "%02X", p[i]);
}

static bool Unhex(const char* in, void* data, size_t n) {
    if (!in || strlen(in) != n * 2) return false;
    BYTE* p = (BYTE*)data;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf_s(in + i * 2, "%2X", &v) != 1) return false;
        p[i] = (BYTE)v;
    }
    return true;
}

// Finish an async call right away. Returns what the X* function itself must return.
static DWORD Complete(XOVERLAPPED* ov, DWORD result, DWORD value = 0) {
    if (!ov) return result;
    ov->InternalLow = result;
    ov->InternalHigh = value;
    ov->dwExtendedError = result == ERROR_SUCCESS ? 0 : HRESULT_FROM_WIN32(result);
    if (ov->hEvent) SetEvent(ov->hEvent);
    if (ov->pCompletionRoutine) ov->pCompletionRoutine(result, value, ov);
    return ERROR_IO_PENDING;
}

static void AddMember(Session& s, XUID xuid) {
    for (int i = 0; i < s.memberCount; i++)
        if (s.members[i] == xuid) return;
    if (s.memberCount < kMaxMembers) s.members[s.memberCount++] = xuid;
}

static void RemoveMember(Session& s, XUID xuid) {
    for (int i = 0; i < s.memberCount; i++)
        if (s.members[i] == xuid) {
            s.members[i] = s.members[--s.memberCount];
            return;
        }
}

// ---- lobby data ----

static void FormatAttrs(const Attributes& a, char* ctx, size_t ctxCap, char* props, size_t propsCap) {
    ctx[0] = props[0] = 0;
    for (int i = 0; i < a.contextCount; i++) {
        char item[32];
        sprintf_s(item, "%lX=%lu;", a.contexts[i].dwContextId, a.contexts[i].dwValue);
        strcat_s(ctx, ctxCap, item);
    }
    for (int i = 0; i < a.propertyCount; i++) {
        char item[48];
        const XUSER_PROPERTY& p = a.properties[i];
        if (p.value.type == kDataInt64) sprintf_s(item, "%lX=%lld;", p.dwPropertyId, p.value.i64Data);
        else sprintf_s(item, "%lX=%ld;", p.dwPropertyId, p.value.nData);
        strcat_s(props, propsCap, item);
    }
}

static void ParseAttrs(const char* ctx, const char* props, Attributes& a) {
    memset(&a, 0, sizeof(a));
    for (const char* p = ctx; p && *p && a.contextCount < kMaxContexts;) {
        unsigned long id, value;
        if (sscanf_s(p, "%lX=%lu", &id, &value) != 2) break;
        a.contexts[a.contextCount++] = {id, value};
        p = strchr(p, ';');
        if (p) p++;
    }
    for (const char* p = props; p && *p && a.propertyCount < kMaxProperties;) {
        unsigned long id;
        long long value;
        if (sscanf_s(p, "%lX=%lld", &id, &value) != 2) break;
        p = strchr(p, ';');
        if (p) p++;
        // Only numbers, as our hosts write them: a string or blob type from someone else's lobby would make the
        // game follow "value" as a pointer.
        BYTE type = (BYTE)(id >> 28);
        if (type != kDataInt32 && type != kDataInt64) continue;
        XUSER_PROPERTY& prop = a.properties[a.propertyCount++];
        memset(&prop, 0, sizeof(prop));
        prop.dwPropertyId = id;
        prop.value.type = type;
        if (type == kDataInt64) prop.value.i64Data = value;
        else prop.value.nData = (LONG)value;
    }
}

static DWORD ContextValue(const Attributes& a, DWORD id) {
    for (int i = 0; i < a.contextCount; i++)
        if (a.contexts[i].dwContextId == id) return a.contexts[i].dwValue;
    return 0xFFFFFFFF;
}

// Caller holds g_lock. Pushes the session's current state into its lobby. Only the lobby owner may write;
// otherwise publishPending stays set and SessionsPump retries once Steam hands the lobby to us.
static void PublishLobby(Session& s) {
    const SteamApi* steam = Steam();
    if (!steam || !s.lobby) return;
    CSteamID lobby(s.lobby);
    char info[sizeof(XSESSION_INFO) * 2 + 1], ctx[256], props[640], num[16];
    Hex(&s.info, sizeof(s.info), info);
    FormatAttrs(s.attrs, ctx, sizeof(ctx), props, sizeof(props));
    s.publishPending = !steam->mm->SetLobbyData(lobby, kLobbyTag, kLobbyVersion);
    if (s.publishPending) return;
    steam->mm->SetLobbyData(lobby, "info", info);
    steam->mm->SetLobbyData(lobby, "ctx", ctx);
    steam->mm->SetLobbyData(lobby, "props", props);
    sprintf_s(num, "%lu", s.publicSlots);
    steam->mm->SetLobbyData(lobby, "pub", num);
    sprintf_s(num, "%lu", s.privateSlots);
    steam->mm->SetLobbyData(lobby, "priv", num);
    sprintf_s(num, "%d", s.memberCount);
    steam->mm->SetLobbyData(lobby, "filled", num);
    sprintf_s(num, "%lX", ContextValue(s.attrs, kContextGameType));
    steam->mm->SetLobbyData(lobby, "type", num);
    sprintf_s(num, "%lX", ContextValue(s.attrs, kContextGameMode));
    steam->mm->SetLobbyData(lobby, "mode", num);
    steam->mm->SetLobbyData(lobby, "started", s.started ? "1" : "0");
    // ASCII, shown by the client's game as-is. A client that merely owns the lobby keeps the host's name.
    if (s.host) steam->mm->SetLobbyData(lobby, "name", LocalGamertag());
}

static void* SessionCtx(const Session& s) {
    return (void*)(ULONG_PTR)(((s.generation & 0xFFFFFF) << 8) | (DWORD)(&s - g_sessions));
}

static Session* FromCtx(void* ctx) {  // caller holds g_lock
    DWORD v = (DWORD)(ULONG_PTR)ctx;
    Session& s = g_sessions[v & 0xFF];
    return s.handle && (s.generation & 0xFFFFFF) == (v >> 8) ? &s : nullptr;
}

static void OnLobbyCreated(void* ctx, const void* result, bool failed) {
    const LobbyCreated_t* r = (const LobbyCreated_t*)result;
    const SteamApi* steam = Steam();
    Lock();
    Session* s = FromCtx(ctx);
    if (failed || !r || r->m_eResult != 1) {
        OverrideLog("!! lobby create failed (io %d, result %d)", failed, r ? r->m_eResult : -1);
    } else if (!s) {
        if (steam) steam->mm->LeaveLobby(CSteamID(r->m_ulSteamIDLobby));  // session went away meanwhile
    } else {
        s->lobby = r->m_ulSteamIDLobby;
        PublishLobby(*s);
        OverrideLog("lobby %016llX created for session %p", s->lobby, s->handle);
    }
    Unlock();
    UpdatePresence();
}

// Already a member (the invite entered it). Steam answers a second JoinLobby on a full lobby with
// "full" (4) although we are in it, and the invite would then leave the lobby as unused after 120 s.
static bool AlreadyInLobby(const SteamApi* steam, uint64 lobby) {
    if (!steam || !lobby) return false;
    CSteamID id(lobby);
    int members = steam->mm->GetNumLobbyMembers(id);
    for (int i = 0; i < members; i++)
        if (steam->mm->GetLobbyMemberByIndex(id, i).AccountId() == LocalAccountId()) return true;
    return false;
}

static void OnLobbyEntered(void* ctx, const void* result, bool failed) {
    const LobbyEnter_t* r = (const LobbyEnter_t*)result;
    const SteamApi* steam = Steam();
    Lock();
    Session* s = FromCtx(ctx);
    bool ok = !failed && r && r->m_EChatRoomEnterResponse == 1;
    if (!ok && s && r && AlreadyInLobby(steam, r->m_ulSteamIDLobby)) {
        s->lobby = r->m_ulSteamIDLobby;
        OverrideLog("lobby %016llX: join answered %lu, but we are already in it; kept for session %p", s->lobby,
                    r->m_EChatRoomEnterResponse, s->handle);
    } else if (!ok) {
        OverrideLog("!! lobby join failed (io %d, response %lu)", failed, r ? r->m_EChatRoomEnterResponse : 0);
    } else if (!s) {
        if (steam) steam->mm->LeaveLobby(CSteamID(r->m_ulSteamIDLobby));
    } else {
        s->lobby = r->m_ulSteamIDLobby;
        OverrideLog("joined lobby %016llX for session %p", s->lobby, s->handle);
    }
    Unlock();
    UpdatePresence();
}

static void LeaveLobbyOf(Session& s) {  // caller holds g_lock
    if (!s.lobby) return;
    if (const SteamApi* steam = Steam()) steam->mm->LeaveLobby(CSteamID(s.lobby));
    OverrideLog("left lobby %016llX", s.lobby);
    s.lobby = 0;
}

static void BrowsePump(const SteamApi& steam);

// diag=1: what the game's matchmaking manager ([0xFF24CC]) is doing, to see why joining a mission under way fails.
// The menu's "joining failed" comes from its task at +ED8 (done flag +0Dh, result +10h, 0x49E600); +EE4 is
// another task, +14h its state, +EECh a flag checked first (0x49E580). Logged when anything changes.
static void JoinDiagTick() {
    if (!OrcsteamDiag()) return;
    static DWORD last[9];
    DWORD now[9] = {};
    BYTE* base = (BYTE*)GetModuleHandleA(nullptr);
    __try {
        BYTE* mgr = *(BYTE**)(base + (0xFF24CC - 0x400000));
        if (!mgr) return;
        now[0] = *(DWORD*)(mgr + 0x14);
        now[1] = *(BYTE*)(mgr + 0xEEC);
        now[2] = *(DWORD*)(mgr + 0xEE8);
        for (int t = 0; t < 2; t++) {
            BYTE* task = *(BYTE**)(mgr + (t ? 0xEE4 : 0xED8));
            if (!task) continue;
            now[3 + t * 3] = **(DWORD**)task - (DWORD)base + 0x400000;  // vtable, as in the exe on disk
            now[4 + t * 3] = task[0x0D];
            now[5 + t * 3] = *(DWORD*)(task + 0x10);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (!memcmp(now, last, sizeof(now))) return;
    memcpy(last, now, sizeof(now));
    OverrideLog("join diag: state %lu, flag %lu, value %lX; task ED8 vt %06lX done %lu result %lX; task EE4 vt %06lX done %lu "
                "result %lX", now[0], now[1], now[2], now[3], now[4], now[5], now[6], now[7], now[8]);
}

// Lobby member data "ovd"="1": this player's orcsteam reads the voice copies on P2P channel 1 (1.6+). A 1.5 player
// has no reader there, so copies sent to them would only pile up in their Steam.
static const char kVoiceCopiesKey[] = "ovd";

static SRWLOCK g_peersLock = SRWLOCK_INIT;
static unsigned long g_peers[16];  // everyone else in our session lobbies, refreshed by SessionsPump
static bool g_peerCopies[16];      // ...and whether they take voice copies
static int g_peerCount;

int SessionPeers(unsigned long* out, int max) {
    AcquireSRWLockShared(&g_peersLock);
    int n = g_peerCount < max ? g_peerCount : max;
    memcpy(out, g_peers, n * sizeof(out[0]));
    ReleaseSRWLockShared(&g_peersLock);
    return n;
}

int SessionVoiceCopyPeers(unsigned long* out, int max) {
    AcquireSRWLockShared(&g_peersLock);
    int n = 0;
    for (int i = 0; i < g_peerCount && n < max; i++)
        if (g_peerCopies[i]) out[n++] = g_peers[i];
    ReleaseSRWLockShared(&g_peersLock);
    return n;
}

void SessionsPump(const SteamApi& steam) {
    // Accept P2P from everyone in our lobbies (the P2P request callback covers the rest).
    DWORD accounts[64];
    bool copies[64];
    int n = 0;
    bool readsCopies = VoiceReadsDirect();
    Lock();
    for (Session& s : g_sessions) {
        if (!s.handle || !s.lobby) continue;
        CSteamID lobby(s.lobby);
        int members = steam.mm->GetNumLobbyMembers(lobby);
        int first = n;
        DWORD sum = (DWORD)members * 0x9E3779B1u;
        for (int i = 0; i < members && n < 64; i++) {
            CSteamID member = steam.mm->GetLobbyMemberByIndex(lobby, i);
            copies[n] = steam.mm->GetLobbyMemberData(lobby, member, kVoiceCopiesKey)[0] == '1';
            accounts[n] = member.AccountId();
            if (accounts[n] == LocalAccountId() && readsCopies && !copies[n] && s.voiceCopiesSet != s.lobby) {
                s.voiceCopiesSet = s.lobby;  // once per lobby; Steam may show it back a little later
                steam.mm->SetLobbyMemberData(lobby, kVoiceCopiesKey, "1");
                OverrideLog("lobby %016llX: we take voice copies (member data %s=1)", s.lobby, kVoiceCopiesKey);
            }
            sum += accounts[n++] * 2654435761u;
        }
        if (sum != s.lobbyMembersSeen) {
            s.lobbyMembersSeen = sum;
            char list[256] = "";
            for (int i = first; i < n; i++) {
                char item[16];
                sprintf_s(item, i > first ? ", %lu" : "%lu", accounts[i]);
                strcat_s(list, item);
            }
            OverrideLog("lobby %016llX (session %p): %d member(s): %s; owner %lu", s.lobby, s.handle, members, list,
                        steam.mm->GetLobbyOwner(lobby).AccountId());
        }
        // After a host change Steam passes the lobby to some remaining member, not necessarily the new host:
        // whoever owns it writes the current host's session info (the game gave it to every member).
        if (s.publishPending && steam.mm->GetLobbyOwner(lobby).AccountId() == LocalAccountId()) {
            PublishLobby(s);
            if (!s.publishPending)
                OverrideLog("lobby %016llX: now ours, data updated (host account %lu)", s.lobby,
                            XnAddrAccountId(&s.info.hostAddress));
        }
    }
    Unlock();
    for (int i = 0; i < n; i++) NetAcceptPeer(accounts[i]);
    AcquireSRWLockExclusive(&g_peersLock);
    g_peerCount = 0;
    for (int i = 0; i < n && g_peerCount < 16; i++) {
        bool seen = accounts[i] == LocalAccountId();
        for (int j = 0; j < g_peerCount && !seen; j++) {
            if (g_peers[j] != accounts[i]) continue;
            seen = true;
            g_peerCopies[j] = g_peerCopies[j] || copies[i];  // in two lobbies: either says so
        }
        if (!seen) {
            g_peerCopies[g_peerCount] = copies[i];
            g_peers[g_peerCount++] = accounts[i];
        }
    }
    ReleaseSRWLockExclusive(&g_peersLock);
    BrowsePump(steam);
    JoinDiagTick();
}

void ActiveSessionKid(XNKID* kid) {
    memset(kid, 0, sizeof(*kid));
    Lock();
    for (Session& s : g_sessions)
        if (s.handle && (s.flags & kCreateUsesMatchmaking)) *kid = s.info.sessionID;
    Unlock();
}

// ---- user contexts / properties (search parameters) ----

static VOID WINAPI My_XUserSetContext(DWORD userIndex, DWORD contextId, DWORD value) {
    if (userIndex != 0) return;
    Lock();
    Attributes& a = g_userAttrs;
    int i = 0;
    while (i < a.contextCount && a.contexts[i].dwContextId != contextId) i++;
    if (i == a.contextCount && a.contextCount < kMaxContexts) a.contextCount++;
    if (i < a.contextCount) a.contexts[i] = {contextId, value};
    Unlock();
}

static VOID WINAPI My_XUserSetProperty(DWORD userIndex, DWORD propertyId, DWORD cbValue, const void* value) {
    if (userIndex != 0 || !value) return;
    BYTE type = (BYTE)(propertyId >> 28);
    if (type != kDataInt32 && type != kDataInt64) return;
    Lock();
    Attributes& a = g_userAttrs;
    int i = 0;
    while (i < a.propertyCount && a.properties[i].dwPropertyId != propertyId) i++;
    if (i == a.propertyCount && a.propertyCount < kMaxProperties) a.propertyCount++;
    if (i < a.propertyCount) {
        XUSER_PROPERTY& p = a.properties[i];
        memset(&p, 0, sizeof(p));
        p.dwPropertyId = propertyId;
        p.value.type = type;
        if (type == kDataInt64 && cbValue >= 8) p.value.i64Data = *(const LONGLONG*)value;
        else p.value.nData = *(const LONG*)value;
    }
    Unlock();
}

// ---- sessions ----

static DWORD WINAPI My_XSessionCreate(DWORD flags, DWORD userIndex, DWORD maxPublic, DWORD maxPrivate,
                                      ULONGLONG* nonce, XSESSION_INFO* info, XOVERLAPPED* ov, HANDLE* ph) {
    if (!ph || !info || !nonce) return ERROR_INVALID_PARAMETER;
    const SteamApi* steam = Steam();
    Lock();
    Session* s = nullptr;
    for (Session& c : g_sessions)
        if (!c.handle) { s = &c; break; }
    if (!s) { Unlock(); return ERROR_NOT_ENOUGH_MEMORY; }

    memset(s, 0, sizeof(*s));
    s->handle = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    s->generation = ++g_generation;
    s->flags = flags;
    s->publicSlots = maxPublic;
    s->privateSlots = maxPrivate;
    s->host = (flags & kCreateHost) != 0;
    s->attrs = g_userAttrs;
    if (s->host) {
        // Host: we invent the session identity. A joining client gets it in *info from the search result.
        Random(&s->info.sessionID, sizeof(s->info.sessionID));
        s->info.sessionID.ab[0] = (s->info.sessionID.ab[0] & 0x0F) | kXnkidOnlinePeer;
        Random(&s->info.keyExchangeKey, sizeof(s->info.keyExchangeKey));
        FillLocalXnAddr(&s->info.hostAddress);
        Random(&s->nonce, sizeof(s->nonce));
        *info = s->info;
        *nonce = s->nonce;
    } else {
        s->info = *info;
        s->nonce = *nonce;
    }
    *ph = s->handle;

    bool matchmaking = (flags & kCreateUsesMatchmaking) != 0;
    int lobbyType = HostedLobbyType();
    if (matchmaking && steam && s->host) {
        SteamAsync(steam->mm->CreateLobby(lobbyType, (int)(maxPublic + maxPrivate)), LobbyCreated_t::k_iCallback,
                   sizeof(LobbyCreated_t), OnLobbyCreated, SessionCtx(*s));
    } else if (matchmaking && steam) {
        uint64 lobby = 0;
        for (FoundLobby& f : g_found)
            if (f.lobby && !memcmp(&f.kid, &s->info.sessionID, sizeof(XNKID))) lobby = f.lobby;
        NetAcceptPeer(XnAddrAccountId(&s->info.hostAddress));
        if (lobby && AlreadyInLobby(steam, lobby)) {
            s->lobby = lobby;
            OverrideLog("already in lobby %016llX (invite), used for session %p", lobby, s->handle);
        } else if (lobby)
            SteamAsync(steam->mm->JoinLobby(CSteamID(lobby)), LobbyEnter_t::k_iCallback, sizeof(LobbyEnter_t),
                       OnLobbyEntered, SessionCtx(*s));
        else
            OverrideLog("!! client session for a host we did not find in a search");
    }
    if (!s->host) {
        char kid[sizeof(XNKID) * 2 + 1];
        Hex(&s->info.sessionID, sizeof(XNKID), kid);
        OverrideLog("session %p: client of host account %lu, kid %s", s->handle, XnAddrAccountId(&s->info.hostAddress), kid);
    }
    OverrideLog("session %p created: flags %03lX, slots %lu+%lu, %s%s, type %lX mode %lX", s->handle, flags, maxPublic,
                maxPrivate, s->host ? "host" : "client",
                matchmaking ? (s->host && lobbyType == kLobbyFriendsOnly ? ", steam lobby (friends only)" : ", steam lobby") : "",
                ContextValue(s->attrs, kContextGameType), ContextValue(s->attrs, kContextGameMode));
    Unlock();
    UpdatePresence();
    return Complete(ov, ERROR_SUCCESS);
}

static DWORD WINAPI My_XSessionDelete(HANDLE h, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s) {
        OverrideLog("session %p deleted", h);
        LeaveLobbyOf(*s);
        s->memberCount = 0;
        s->started = false;
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionStart(HANDLE h, DWORD flags, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s) {
        OverrideLog("session %p started (flags %lX)", h, flags);
        s->started = true;
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionEnd(HANDLE h, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s) {
        OverrideLog("session %p ended", h);
        s->started = false;
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionModify(HANDLE h, DWORD flags, DWORD maxPublic, DWORD maxPrivate, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s) {
        s->flags = (s->flags & (kCreateHost | kCreateUsesMatchmaking)) | (flags & ~(kCreateHost | kCreateUsesMatchmaking));
        s->publicSlots = maxPublic;
        s->privateSlots = maxPrivate;
        OverrideLog("session %p modified: flags %03lX, slots %lu+%lu", h, s->flags, maxPublic, maxPrivate);
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionJoinLocal(HANDLE h, DWORD count, const DWORD* userIndexes, const BOOL* privateSlots,
                                        XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s) {
        for (DWORD i = 0; i < count; i++)
            if (userIndexes && userIndexes[i] == 0) AddMember(*s, LocalXuid());
        OverrideLog("session %p: we joined locally (%lu user(s))", h, count);
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionLeaveLocal(HANDLE h, DWORD count, const DWORD* userIndexes, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s) {
        for (DWORD i = 0; i < count; i++)
            if (userIndexes && userIndexes[i] == 0) RemoveMember(*s, LocalXuid());
        OverrideLog("session %p: we left locally (%lu user(s))", h, count);
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionJoinRemote(HANDLE h, DWORD count, const XUID* xuids, const BOOL* privateSlots,
                                         XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s && xuids) {
        for (DWORD i = 0; i < count; i++) {
            AddMember(*s, xuids[i]);
            OverrideLog("session %p: remote player %016llX joined", h, xuids[i]);
        }
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionLeaveRemote(HANDLE h, DWORD count, const XUID* xuids, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s && xuids) {
        for (DWORD i = 0; i < count; i++) {
            RemoveMember(*s, xuids[i]);
            OverrideLog("session %p: remote player %016llX left", h, xuids[i]);
        }
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

static DWORD WINAPI My_XSessionMigrateHost(HANDLE h, DWORD userIndex, XSESSION_INFO* info, XOVERLAPPED* ov) {
    Lock();
    Session* s = Find(h);
    if (s && info) {
        if (userIndex == 0) {
            // We are the new host: our address goes to the game, which sends it to the others.
            s->host = true;
            FillLocalXnAddr(&s->info.hostAddress);
            *info = s->info;
            OverrideLog("session %p: we are the host now", h);
        } else {
            // XUSER_INDEX_NONE (0xFE): someone else is the new host and *info is theirs (input, not output).
            s->host = false;
            s->info = *info;
            NetAcceptPeer(XnAddrAccountId(&info->hostAddress));
            OverrideLog("session %p: host moved to account %lu", h, XnAddrAccountId(&info->hostAddress));
        }
        s->publishPending = true;
        if (s->host) PublishLobby(*s);
    }
    Unlock();
    UpdatePresence();
    return Complete(ov, s ? ERROR_SUCCESS : ERROR_INVALID_HANDLE);
}

// ---- helpers for invites.cpp ----

DWORD CompleteOverlapped(XOVERLAPPED* ov, DWORD result, DWORD value) {
    return Complete(ov, result, value);
}

uint64 HostedLobby() {
    uint64 lobby = 0;
    Lock();
    for (Session& s : g_sessions)
        if (s.handle && s.host && s.lobby) lobby = s.lobby;
    Unlock();
    return lobby;
}

bool LobbyInUse(uint64 lobby) {
    bool used = false;
    Lock();
    for (Session& s : g_sessions)
        if (s.handle && s.lobby == lobby) used = true;
    Unlock();
    return used;
}

// A lobby we learned about from an invite: the client session for its kid will join it.
void RegisterFoundLobby(const XNKID& kid, uint64 lobby) {
    Lock();
    FoundLobby* slot = &g_found[0];
    for (FoundLobby& f : g_found) {
        if (!memcmp(&f.kid, &kid, sizeof(kid))) { slot = &f; break; }
        if (!f.lobby) { slot = &f; break; }
    }
    *slot = {kid, lobby};
    Unlock();
}

// Leaderboards (leaderboards.cpp): our own scores go to Steam, everyone else's are theirs to upload.
static DWORD WINAPI My_XSessionWriteStats(HANDLE h, XUID xuid, DWORD numViews, const void* views, XOVERLAPPED* ov) {
    LeaderboardsWrite(xuid, numViews, views);
    return Complete(ov, ERROR_SUCCESS);
}

// ---- search ----

// Per result: the result itself, its contexts, its properties (+1 for the host name) and the name text.
static const DWORD kResultSlotSize = sizeof(XSESSION_SEARCHRESULT) + kMaxContexts * sizeof(XUSER_CONTEXT) +
                                     (kMaxProperties + 1) * sizeof(XUSER_PROPERTY) + kHostNameChars * sizeof(WCHAR);

// Pump thread: lobby list arrived. Fill the game's buffer and complete its overlapped.
static void OnLobbyList(void* ctx, const void* result, bool failed) {
    const SteamApi* steam = Steam();
    const LobbyMatchList_t* r = (const LobbyMatchList_t*)result;
    Lock();
    Search sr = g_search;
    g_search.active = false;
    if (!sr.active) { Unlock(); return; }

    DWORD found = (!failed && r && steam) ? r->m_nLobbiesMatching : 0;
    DWORD cap = *sr.cbResults;
    DWORD overhead = sizeof(XSESSION_SEARCHRESULT_HEADER) + 8;  // header + alignment slack for the property area
    DWORD maxFit = cap > overhead ? (cap - overhead) / kResultSlotSize : 0;
    XSESSION_SEARCHRESULT* out = (XSESSION_SEARCHRESULT*)((BYTE*)sr.results + sizeof(XSESSION_SEARCHRESULT_HEADER));
    BYTE* extra = (BYTE*)(out + (maxFit ? maxFit : 0));
    extra = (BYTE*)(((ULONG_PTR)extra + 7) & ~(ULONG_PTR)7);
    DWORD count = 0, skipped = 0;
    memset(g_found, 0, sizeof(g_found));

    for (DWORD i = 0; i < found && count < maxFit && count < sr.wantResults; i++) {
        CSteamID lobby = steam->mm->GetLobbyByIndex((int)i);
        XSESSION_INFO info;
        if (!Unhex(steam->mm->GetLobbyData(lobby, "info"), &info, sizeof(info))) { skipped++; continue; }
        // Our own game is skipped, except for self-tests (ORCSTEAM_SEARCH_SELF=1).
        if (XnAddrAccountId(&info.hostAddress) == LocalAccountId() && !GetEnvironmentVariableA("ORCSTEAM_SEARCH_SELF", nullptr, 0)) {
            skipped++;
            continue;
        }
        Attributes attrs;
        ParseAttrs(steam->mm->GetLobbyData(lobby, "ctx"), steam->mm->GetLobbyData(lobby, "props"), attrs);
        if ((sr.wantType != 0xFFFFFFFF && ContextValue(attrs, kContextGameType) != sr.wantType) ||
            (sr.wantMode != 0xFFFFFFFF && ContextValue(attrs, kContextGameMode) != sr.wantMode)) {
            skipped++;
            continue;
        }
        DWORD pub = (DWORD)atoi(steam->mm->GetLobbyData(lobby, "pub"));
        DWORD priv = (DWORD)atoi(steam->mm->GetLobbyData(lobby, "priv"));
        DWORD filled = (DWORD)atoi(steam->mm->GetLobbyData(lobby, "filled"));
        if (pub > kMaxSlots) pub = kMaxSlots;  // someone else's lobby: the game's own sessions have at most 8
        if (priv > kMaxSlots) priv = kMaxSlots;
        if (filled > pub) filled = pub;

        XSESSION_SEARCHRESULT& res = out[count];
        memset(&res, 0, sizeof(res));
        res.info = info;
        res.dwFilledPublicSlots = filled;
        res.dwOpenPublicSlots = pub - filled;
        res.dwOpenPrivateSlots = priv;
        res.cContexts = attrs.contextCount;
        res.pContexts = (XUSER_CONTEXT*)extra;
        memcpy(extra, attrs.contexts, attrs.contextCount * sizeof(XUSER_CONTEXT));
        extra += kMaxContexts * sizeof(XUSER_CONTEXT);
        XUSER_PROPERTY* props = (XUSER_PROPERTY*)extra;
        memcpy(props, attrs.properties, attrs.propertyCount * sizeof(XUSER_PROPERTY));
        extra += (kMaxProperties + 1) * sizeof(XUSER_PROPERTY);
        WCHAR* name = (WCHAR*)extra;
        extra += kHostNameChars * sizeof(WCHAR);
        const char* utf8 = steam->mm->GetLobbyData(lobby, "name");
        if (!utf8 || !*utf8 || !MultiByteToWideChar(CP_UTF8, 0, utf8, -1, name, kHostNameChars)) wcscpy_s(name, kHostNameChars, L"Player");
        name[kHostNameChars - 1] = 0;
        XUSER_PROPERTY& hostName = props[attrs.propertyCount];
        memset(&hostName, 0, sizeof(hostName));
        hostName.dwPropertyId = kPropertyHostName;
        hostName.value.type = kDataUnicode;
        hostName.value.string.cbData = (DWORD)((wcslen(name) + 1) * sizeof(WCHAR));
        hostName.value.string.pwszData = name;
        res.cProperties = attrs.propertyCount + 1;
        res.pProperties = props;

        if (count < (DWORD)kMaxFound) g_found[count] = {info.sessionID, lobby.v};
        OverrideLog("  found lobby %016llX: host account %lu, %lu/%lu players, type %lX mode %lX", lobby.v,
                    XnAddrAccountId(&info.hostAddress), filled, pub, ContextValue(attrs, kContextGameType),
                    ContextValue(attrs, kContextGameMode));
        count++;
    }
    sr.results->dwSearchResults = count;
    sr.results->pResults = out;
    OverrideLog("session search done: %lu lobbies from steam, %lu returned, %lu skipped%s", found, count, skipped,
                failed ? " (steam call failed)" : "");
    Unlock();

    if (sr.ov) Complete(sr.ov, ERROR_SUCCESS);
    if (sr.syncDone) {
        g_search.syncResult = ERROR_SUCCESS;
        SetEvent(sr.syncDone);
    }
}

static DWORD WINAPI My_XSessionSearch(DWORD procedureIndex, DWORD userIndex, DWORD numResults, WORD numProperties,
                                      WORD numContexts, XUSER_PROPERTY* properties, XUSER_CONTEXT* contexts,
                                      DWORD* cbResults, XSESSION_SEARCHRESULT_HEADER* results, XOVERLAPPED* ov) {
    if (!cbResults || !numResults) return ERROR_INVALID_PARAMETER;
    DWORD need = sizeof(XSESSION_SEARCHRESULT_HEADER) + numResults * kResultSlotSize + 8;
    if (*cbResults < need || !results) {
        *cbResults = need;
        return ERROR_INSUFFICIENT_BUFFER;
    }
    const SteamApi* steam = Steam();
    results->dwSearchResults = 0;
    results->pResults = nullptr;
    if (!steam) return Complete(ov, ERROR_SUCCESS);

    Lock();
    if (g_search.active) {  // one search at a time: answer the newer one with nothing
        Unlock();
        return Complete(ov, ERROR_SUCCESS);
    }
    memset(&g_search, 0, sizeof(g_search));
    g_search.active = true;
    g_search.wantResults = numResults;
    g_search.wantType = g_search.wantMode = 0xFFFFFFFF;
    for (WORD i = 0; contexts && i < numContexts; i++) {
        if (contexts[i].dwContextId == kContextGameType) g_search.wantType = contexts[i].dwValue;
        if (contexts[i].dwContextId == kContextGameMode) g_search.wantMode = contexts[i].dwValue;
    }
    g_search.cbResults = cbResults;
    g_search.results = results;
    g_search.ov = ov;
    if (ov) ov->InternalLow = ERROR_IO_PENDING;
    else g_search.syncDone = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    HANDLE syncDone = g_search.syncDone;
    Unlock();

    OverrideLog("session search: procedure %lu, want %lu, %u props, %u contexts, type %lX mode %lX", procedureIndex,
                numResults, numProperties, numContexts, g_search.wantType, g_search.wantMode);
    steam->mm->AddRequestLobbyListStringFilter(kLobbyTag, kLobbyVersion, kLobbyCompareEqual);
    steam->mm->AddRequestLobbyListDistanceFilter(kLobbyDistanceWorldwide);
    steam->mm->AddRequestLobbyListResultCountFilter(kMaxFound);
    SteamAsync(steam->mm->RequestLobbyList(), LobbyMatchList_t::k_iCallback, sizeof(LobbyMatchList_t), OnLobbyList,
               nullptr);

    if (ov) return ERROR_IO_PENDING;
    WaitForSingleObject(syncDone, kSyncSearchTimeoutMs);
    Lock();
    g_search.active = false;
    g_search.syncDone = nullptr;
    Unlock();
    CloseHandle(syncDone);
    return ERROR_SUCCESS;
}

// ---- open games, for the main menu (overlay.cpp) ----
// The same Steam list the game's search asks for (only orcsteam=1, worldwide), so one answering the other's
// request does no harm. Asked every kBrowseEveryMs while we are in the menus: not in a game's lobby and no
// character of ours in the world. Friends-only lobbies are not listed by Steam at all. Only games with a free
// place; those waiting in the lobby first, then missions under way (joining those does not work reliably yet,
// see NOTES). Ctrl+1..8 joins one the way Steam's "Join game" does (invites.cpp).

static const DWORD kBrowseEveryMs = 30000, kBrowseStaleMs = 90000, kJoiningShownMs = 15000;
static BrowseGame g_browse[kBrowseMax];
static int g_browseCount;
static DWORD g_browseTick;  // when the list arrived, 0 = never
static bool g_browsePending, g_inMenus;  // g_inMenus: in the menus for a moment (pump thread decides)
static char g_joiningHost[16];
static DWORD g_joiningTick;

static void OnBrowseList(void* ctx, const void* result, bool failed) {
    const SteamApi* steam = Steam();
    const LobbyMatchList_t* r = (const LobbyMatchList_t*)result;
    BrowseGame games[kBrowseMax];
    int n = 0;
    DWORD found = (!failed && r && steam) ? r->m_nLobbiesMatching : 0;
    for (int pass = 0; pass < 2; pass++)  // waiting in the lobby, then under way
    for (DWORD i = 0; i < found && n < kBrowseMax; i++) {
        CSteamID lobby = steam->mm->GetLobbyByIndex((int)i);
        XSESSION_INFO info;
        if (!Unhex(steam->mm->GetLobbyData(lobby, "info"), &info, sizeof(info))) continue;
        if (XnAddrAccountId(&info.hostAddress) == LocalAccountId()) continue;
        bool started = steam->mm->GetLobbyData(lobby, "started")[0] == '1';
        if (started != (pass == 1)) continue;
        BrowseGame& g = games[n];
        memset(&g, 0, sizeof(g));
        g.started = started;
        g.mode = (DWORD)atoi(steam->mm->GetLobbyData(lobby, "mode"));
        g.slots = (DWORD)atoi(steam->mm->GetLobbyData(lobby, "pub"));
        g.filled = (DWORD)steam->mm->GetNumLobbyMembers(lobby);
        if (g.slots > kMaxSlots) g.slots = kMaxSlots;
        if (!g.slots || g.filled >= g.slots) continue;  // full
        g.lobby = lobby.v;
        SteamNameToGamertag(steam->mm->GetLobbyData(lobby, "name"), g.host, sizeof(g.host));  // as the game shows it
        if (!g.host[0]) strcpy_s(g.host, "Player");
        n++;
    }
    Lock();
    memcpy(g_browse, games, n * sizeof(games[0]));
    g_browseCount = n;
    g_browseTick = GetTickCount() | 1;
    g_browsePending = false;
    Unlock();
    static int lastLogged = -1;
    if (n != lastLogged) {
        lastLogged = n;
        int underWay = 0;
        for (int i = 0; i < n; i++) underWay += games[i].started ? 1 : 0;
        OverrideLog("browse: %d open game(s) of other players, %d of them under way", n, underWay);
    }
}

static bool InMenus() {
    if (!SpatialActive()) return false;  // without the Wwise hooks we cannot tell a menu from a level
    SpatialPoint me;
    if (SpatialLocalCharacter(&me)) return false;
    for (const Session& s : g_sessions)  // caller holds g_lock
        if (s.handle && s.lobby) return false;
    return true;
}

// Pump thread, every 250 ms.
static void BrowsePump(const SteamApi& steam) {
    static DWORD menuSince;
    DWORD now = GetTickCount();
    Lock();
    bool menus = InMenus();
    if (!menus) menuSince = 0;
    else if (!menuSince) menuSince = now | 1;
    g_inMenus = menus && now - menuSince > 2000;  // a moment first: a level loading looks the same for a second
    bool ask = g_inMenus && !g_search.active && !g_browsePending && (!g_browseTick || now - g_browseTick >= kBrowseEveryMs);
    if (ask) g_browsePending = true;
    // Ctrl+number: join that game (only while our window is in front).
    static bool wasDown[kBrowseMax];
    uint64 join = 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    bool ctrl = pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_CONTROL) & 0x8000);
    for (int i = 0; i < kBrowseMax; i++) {
        bool down = ctrl && (GetAsyncKeyState('1' + i) & 0x8000);
        if (down && !wasDown[i] && g_inMenus && i < g_browseCount && g_browseTick && now - g_browseTick < kBrowseStaleMs &&
            now - g_joiningTick >= kJoiningShownMs) {
            join = g_browse[i].lobby;
            strcpy_s(g_joiningHost, g_browse[i].host);
            g_joiningTick = now | 1;
        }
        wasDown[i] = down;
    }
    Unlock();
    if (join) {
        OverrideLog("browse: joining %s's game, lobby %016llX", g_joiningHost, join);
        InvitesJoinLobby(join);
    }
    if (!ask) return;
    steam.mm->AddRequestLobbyListStringFilter(kLobbyTag, kLobbyVersion, kLobbyCompareEqual);
    steam.mm->AddRequestLobbyListDistanceFilter(kLobbyDistanceWorldwide);
    steam.mm->AddRequestLobbyListResultCountFilter(kMaxFound);
    SteamAsync(steam.mm->RequestLobbyList(), LobbyMatchList_t::k_iCallback, sizeof(LobbyMatchList_t), OnBrowseList, nullptr);
}

int SessionsOpenGames(BrowseGame* out, int max, char* joining, int joiningCap) {
    int n = -1;
    DWORD now = GetTickCount();
    Lock();
    joining[0] = 0;
    if (g_inMenus) {
        n = 0;
        if (g_browseTick && now - g_browseTick < kBrowseStaleMs) {
            n = g_browseCount < max ? g_browseCount : max;
            memcpy(out, g_browse, n * sizeof(out[0]));
        }
        if (g_joiningTick && now - g_joiningTick < kJoiningShownMs) strncpy_s(joining, joiningCap, g_joiningHost, _TRUNCATE);
    }
    Unlock();
    return n;
}

// ---- overlapped results and handles ----

static DWORD WINAPI My_XGetOverlappedResult(XOVERLAPPED* ov, DWORD* result, BOOL wait) {
    if (!ov) return ERROR_INVALID_PARAMETER;
    if (ov->InternalLow == ERROR_IO_PENDING) {
        if (!wait) return ERROR_IO_INCOMPLETE;
        if (ov->hEvent) WaitForSingleObject(ov->hEvent, INFINITE);
        while (ov->InternalLow == ERROR_IO_PENDING) Sleep(1);
    }
    if (result) *result = (DWORD)ov->InternalHigh;
    return (DWORD)ov->InternalLow;
}

static DWORD WINAPI My_XGetOverlappedExtendedError(XOVERLAPPED* ov) {
    if (!ov) return HRESULT_FROM_WIN32(GetLastError());
    if (ov->InternalLow == ERROR_IO_PENDING) return HRESULT_FROM_WIN32(ERROR_IO_INCOMPLETE);
    return ov->dwExtendedError ? ov->dwExtendedError : HRESULT_FROM_WIN32((DWORD)ov->InternalLow);
}

static BOOL WINAPI My_XCloseHandle(HANDLE h) {
    if (InvitesCloseHandle(h) || LeaderboardsCloseHandle(h)) return TRUE;
    Lock();
    Session* s = Find(h);
    if (s) {
        LeaveLobbyOf(*s);
        OverrideLog("session %p closed", h);
        CloseHandle(s->handle);
        memset(s, 0, sizeof(*s));
    }
    Unlock();
    if (s) UpdatePresence();
    return s ? TRUE : FALSE;  // other handles: the old stub closed nothing and returned 0
}

const Override kSessionOverrides[] = {
    {1082, (void*)My_XGetOverlappedExtendedError},
    {1083, (void*)My_XGetOverlappedResult},
    {5251, (void*)My_XCloseHandle},
    {5276, (void*)My_XUserSetProperty},
    {5277, (void*)My_XUserSetContext},
    {5300, (void*)My_XSessionCreate},
    {5317, (void*)My_XSessionWriteStats},
    {5318, (void*)My_XSessionStart},
    {5321, (void*)My_XSessionSearch},
    {5322, (void*)My_XSessionModify},
    {5323, (void*)My_XSessionMigrateHost},
    {5325, (void*)My_XSessionLeaveLocal},
    {5326, (void*)My_XSessionJoinRemote},
    {5327, (void*)My_XSessionJoinLocal},
    {5330, (void*)My_XSessionDelete},
    {5332, (void*)My_XSessionEnd},
    {5336, (void*)My_XSessionLeaveRemote},
};
const int kSessionOverrideCount = sizeof(kSessionOverrides) / sizeof(kSessionOverrides[0]);
