#pragma once

struct Override { unsigned ord; void* fn; };

// Sign-in / identity (overrides.cpp)
extern const Override kOverrides[];
extern const int kOverrideCount;

// Sessions, overlapped results, handles (sessions.cpp)
extern const Override kSessionOverrides[];
extern const int kSessionOverrideCount;

// Everything the old xlive-dummy stub used to answer (compat.cpp)
extern const Override kCompatOverrides[];
extern const int kCompatOverrideCount;

void OverrideLog(const char* fmt, ...);

// [orcsteam] settings from orcsteam.ini next to the DLL (core.cpp); the file is optional.
int OrcsteamIniInt(const char* key, int fallback);
void OrcsteamIniString(const char* key, const char* fallback, char* out, unsigned long cap);
void OrcsteamIniSet(const char* key, const char* value);  // writes orcsteam.ini (the in-game settings)
int OrcsteamParseKey(const char* name);  // "V", "F5", "mouse4", "0x14"...: virtual key, 0 for "", -1 unknown
void OrcsteamKeyName(int vk, char* out, unsigned long cap);  // the name OrcsteamParseKey reads back
bool OrcsteamDiag();  // diag=1 in orcsteam.ini (or ORCSTEAM_DIAG=1): detailed network log for test builds

// Transport: sockets, XNet addresses, QoS (net.cpp)
extern const Override kNetOverrides[];
extern const int kNetOverrideCount;

void NetAcceptPeer(unsigned long accountId);  // remember a peer's address, allow its P2P traffic
bool NetAllowed(unsigned long accountId);     // in one of our lobbies, or the game sent to them lately
void NetGameSocket(unsigned int s, unsigned short port);  // a port (network order) the game receives on
void NetGameSocketClosed(unsigned int s);

struct XNKID;
struct XOVERLAPPED;
void ActiveSessionKid(XNKID* kid);  // sessions.cpp; zeros if none
unsigned long CompleteOverlapped(XOVERLAPPED* ov, unsigned long result, unsigned long value);
unsigned long long HostedLobby();   // Steam lobby of the session we host, 0 if none
bool LobbyInUse(unsigned long long lobby);
void RegisterFoundLobby(const XNKID& kid, unsigned long long lobby);
int SessionPeers(unsigned long* out, int max);  // accounts of everyone else in our session lobbies; any thread
int SessionVoiceCopyPeers(unsigned long* out, int max);  // those of them whose orcsteam takes voice copies (1.6+)
static const int kBrowseMax = 8;
// Another player's public game with a free place; mode: 0 campaign, 1 versus; started: a mission under way.
struct BrowseGame { char host[16]; unsigned long mode, filled, slots, started; unsigned long long lobby; };
int SessionsOpenGames(BrowseGame* out, int max, char* joining, int joiningCap);  // -1 while not in the menus;
                                                                                 // joining: host we are joining, or ""

// Voice chat behind the game's voice system (voice.cpp)
extern const Override kVoiceOverrides[];
extern const int kVoiceOverrideCount;
void VoiceShutdown();  // stop the voice thread before Steam goes away
bool VoiceReadsDirect();  // the voice thread reads our voice channel (else net.cpp throws its packets away)
static const int kVoiceNameMax = 32;
struct VoiceTalking { unsigned long account; wchar_t name[kVoiceNameMax]; };  // name empty while Steam does not know it
int VoiceTalkingNow(VoiceTalking* out, int max);  // who is talking right now, we first; any thread
void VoiceReloadSettings();  // voice_key and voice_volume again from orcsteam.ini (the in-game settings)

// Over the game (overlay.cpp): who is talking (voice_overlay=0 turns it off), open games in the main menu
// (menu_games=0), the settings panel (settings_key, F10)
void OverlaySetDevice(void* device);  // XLiveInitializeEx: the game's IDirect3DDevice9 (as IUnknown)

// Where things are, from the game's Wwise sound engine (spatial.cpp). Positions are in Wwise space.
static const int kSpatialEnvs = 2;
struct SpatialPoint { float pos[3]; int envCount; unsigned long envId[kSpatialEnvs]; float envValue[kSpatialEnvs]; };
struct SpatialFrame { float pos[3], front[3], top[3]; };
void SpatialTick();                           // pump thread, every 250 ms: hooks, diag report
bool SpatialActive();                         // the hooks are in (voice_spatial or diag)
bool SpatialListener(SpatialFrame* out);      // the camera; false in menus
bool SpatialLocalCharacter(SpatialPoint* out);  // our character and its acoustic environments
const char* SpatialName(unsigned long id);    // the text the game hashed into this Wwise ID, if seen

// Game patches by orcsteam.ini (unlock.cpp)
void UnlockModes();  // nemesis=1: the Xbox-only Nemesis mode in the versus menu

// Game options by orcsteam.ini (tweaks.cpp): skip_intro=1, fov=<percent>, sprint_zoom=0, sprint_wobble=0, bloom=0
void GameTweaksInstall();  // DllMain, before the exe runs
void GameTweaksTick();     // pump thread, every 250 ms

// Leaderboards in Steam (leaderboards.cpp): the game's stats views; LeaderboardsPump in steam.h
extern const Override kLeaderboardOverrides[];
extern const int kLeaderboardOverrideCount;
void LeaderboardsWrite(unsigned long long xuid, unsigned long numViews, const void* views);  // XSessionWriteStats
unsigned long LeaderboardsEnumerate(void* h, void* buffer, unsigned long cbBuffer, unsigned long* items, XOVERLAPPED* ov,
                                    bool* ours);  // XEnumerate on a stats enumerator
bool LeaderboardsCloseHandle(void* h);  // true if h was one of ours

// Invites, friends, notifications (invites.cpp)
extern const Override kInviteOverrides[];
extern const int kInviteOverrideCount;
bool InvitesCloseHandle(void* h);  // true if h was one of ours (friends enumerator)
void InvitesJoinLobby(unsigned long long lobby);  // join as if "Join game" was clicked in Steam; any thread
void SteamNameToGamertag(const char* utf8, char* out, unsigned int cap);

// Identity and virtual addresses (overrides.cpp)
struct XNADDR;
unsigned long long LocalXuid();
unsigned long LocalAccountId();
const char* LocalGamertag();  // ASCII, what the game shows as our name
void FillLocalXnAddr(XNADDR* addr);
void FillXnAddrFor(unsigned long accountId, XNADDR* addr);
unsigned long VirtualIpFor(unsigned long accountId);  // network byte order
unsigned long XnAddrAccountId(const XNADDR* addr);
