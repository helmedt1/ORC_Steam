// Leaderboards: the game's four stats views kept in Steam leaderboards of the game's own app (209100).
//
// The views come from the SPA inside the exe (XDBF at file offset 0xBECF1C, XVC2 section): each has a rating
// (what the board is sorted by) and columns 1..N, every one a LONGLONG property. After a mission the game writes
// all four with XSessionWriteStats; the values are running totals from its save, so a Steam entry is simply
// replaced (ForceUpdate). The game's view list is odd: dwNumProperties counts on from view to view (15, 21, 27,
// 37 for 15, 6, 6, 10 real ones) and runs past its array, so only the leading properties of a view's own set are
// taken. Steam: score = rating (int32), details = columns 1..N.
//
// The leaderboard menu reads through enumerators (XUserCreateStatsEnumeratorByRank / ByXuid, then XEnumerate):
// by rank -> Steam's global range, around us -> GlobalAroundUser, around anyone else -> that player's own entry
// (DownloadLeaderboardEntriesForUsers). Names come from Steam; for players who are not friends Steam may need
// a moment, so a finished download waits up to kNamesWaitMs for them.
//
// The menu asks again and again: after the first page it wants rows 21.. every 0.5 s for as long as it is open
// (my log 01.11: 172 requests in 85 s). So a download is kept for kCacheMs and asked again only after that, and a
// page past the board's end (its size known for kCacheMs) is answered empty without Steam. Our upload forgets
// what was kept for that board.
//
// Steam calls are made on the pump thread only (LeaderboardsPump, every 250 ms, and the async completions).

#define WIN32_LEAN_AND_MEAN
#include "xlive_types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "overrides.h"
#include "steam.h"

static const int kViewCount = 4, kMaxColumns = 16, kMaxRows = 100, kMaxEnums = 8, kMaxSpecs = 4;
static const DWORD kNamesWaitMs = 1500, kSyncWaitMs = 8000, kCacheMs = 10000;
static const int kCacheSlots = 8;
static const XUID kOnlineXuidBase = 0x0009000000000000ull;
static const int kRequestForUser = -1;  // StatsEnum::request: DownloadLeaderboardEntriesForUsers for StatsEnum::user

struct ViewDef { DWORD id; DWORD rating; int columns; DWORD props[kMaxColumns]; const char* board; };  // props[c-1]: column c
static const ViewDef kViews[kViewCount] = {
    {63, 0x2000000B, 14, {0x2000004E, 0x20000023, 0x20000027, 0x20000026, 0x2000001B, 0x20000024, 0x20000032, 0x20000033,
                          0x20000034, 0x20000035, 0x20000036, 0x20000037, 0x20000038, 0x20000039}, "orcsteam_view63"},
    {64, 0x20000029, 5, {0x2000004E, 0x2000001F, 0x20000020, 0x20000021, 0x20000022}, "orcsteam_view64"},
    {65, 0x2000000E, 5, {0x2000004E, 0x2000001C, 0x2000001D, 0x2000001E, 0x2000003A}, "orcsteam_view65"},
    {66, 0x2000003B, 9, {0x2000004E, 0x2000003C, 0x2000003D, 0x2000003E, 0x2000003F, 0x20000040, 0x20000041, 0x20000042,
                         0x20000043}, "orcsteam_view66"},
};

// GFWL layouts (xlive SDK, default packing).
static const BYTE kDataInt32 = 1, kDataInt64 = 2;
struct StatsData { BYTE type; LONGLONG i64; };  // XUSER_DATA as far as numbers go (16 bytes, value at +8)
struct StatsProperty { DWORD dwPropertyId; StatsData value; };  // XUSER_PROPERTY
struct StatsViewProperties { DWORD dwViewId; DWORD dwNumProperties; StatsProperty* pProperties; };  // XSESSION_VIEW_PROPERTIES
struct XUSER_STATS_SPEC { DWORD dwViewId; DWORD dwNumColumnIds; WORD rgwColumnIds[64]; };
struct XUSER_STATS_COLUMN { WORD wColumnId; StatsData Value; };
struct XUSER_STATS_ROW { XUID xuid; DWORD dwRank; LONGLONG i64Rating; CHAR szGamertag[16]; DWORD dwNumColumns; XUSER_STATS_COLUMN* pColumns; };
struct XUSER_STATS_VIEW { DWORD dwViewId; DWORD dwTotalViewRows; DWORD dwNumRows; XUSER_STATS_ROW* pRows; };
struct XUSER_STATS_READ_RESULTS { DWORD dwNumViews; XUSER_STATS_VIEW* pViews; };

struct Board { SteamLeaderboard_t handle; bool finding, failed; int total; DWORD totalTick; };  // totalTick 0: size unknown
struct Upload { bool pending; int score; int details[kMaxColumns]; };
struct Row { uint64 steamId; int rank, score; int details[kMaxColumns]; char name[16]; };
struct ViewRead { int view; bool started, done; int total, count; Row rows[kMaxRows]; };  // view: kViews index, -1 unknown
struct StatsEnum {
    HANDLE handle;
    int request, start, end;  // Steam request and its range
    uint64 user;              // kRequestForUser: whose entry
    bool empty;               // nothing Steam can answer
    DWORD rows;
    int numSpecs;
    XUSER_STATS_SPEC specs[kMaxSpecs];
    ViewRead* reads;      // numSpecs of them
    DWORD namesUntil;     // all downloads done: names awaited until then (0 = not yet done)
    bool ready, delivered;
    bool waiting;         // an XEnumerate waits for the data
    void* buffer;
    DWORD cbBuffer;
    XOVERLAPPED* ov;
    HANDLE syncDone;      // a waiting XEnumerate without overlapped
};

// A download kept for the same question asked again (tick 0: free).
struct Cached { int view, request, start, end; uint64 user; DWORD tick; ViewRead data; };

static SRWLOCK g_lock = SRWLOCK_INIT;
static Board g_boards[kViewCount];
static Upload g_uploads[kViewCount];
static StatsEnum g_enums[kMaxEnums];
static Cached g_cache[kCacheSlots];

static bool Fresh(DWORD tick, DWORD now) { return tick && now - tick < kCacheMs; }

// Caller holds g_lock.
static Cached* CacheFind(int view, int request, int start, int end, uint64 user, DWORD now) {
    for (Cached& c : g_cache)
        if (Fresh(c.tick, now) && c.view == view && c.request == request && c.start == start && c.end == end && c.user == user)
            return &c;
    return nullptr;
}

static void CacheForget(int view) {
    for (Cached& c : g_cache)
        if (c.view == view) c.tick = 0;
    g_boards[view].totalTick = 0;
}

static void Lock() { AcquireSRWLockExclusive(&g_lock); }
static void Unlock() { ReleaseSRWLockExclusive(&g_lock); }

static int ViewIndex(DWORD id) {
    for (int i = 0; i < kViewCount; i++)
        if (kViews[i].id == id) return i;
    return -1;
}

static int ClampInt(LONGLONG v) { return v > 0x7FFFFFFF ? 0x7FFFFFFF : v < -0x7FFFFFFF ? -0x7FFFFFFF : (int)v; }

// ---- writing ----

// Column of a property in a view: 0 = the rating, 1..N, -1 not in this view.
static int ColumnOf(const ViewDef& v, DWORD prop) {
    if (prop == v.rating) return 0;
    for (int c = 0; c < v.columns; c++)
        if (v.props[c] == prop) return c + 1;
    return -1;
}

void LeaderboardsWrite(XUID xuid, DWORD numViews, const void* views) {
    if (!views || (DWORD)xuid != LocalAccountId()) return;  // Steam takes only our own scores
    const StatsViewProperties* list = (const StatsViewProperties*)views;
    __try {
        for (DWORD v = 0; v < numViews && v < 16; v++) {
            int index = ViewIndex(list[v].dwViewId);
            if (index < 0) {
                OverrideLog("!! leaderboards: unknown view %lu written, skipped", list[v].dwViewId);
                continue;
            }
            const ViewDef& def = kViews[index];
            Upload up = {true};
            bool rated = false;
            int taken = 0;
            char text[512] = "";
            for (DWORD i = 0; i < list[v].dwNumProperties && i < 64; i++) {
                const StatsProperty& p = list[v].pProperties[i];
                int column = ColumnOf(def, p.dwPropertyId);
                if (column < 0) break;  // the next view's properties (the game's counts run on)
                LONGLONG value = p.value.type == kDataInt64 ? p.value.i64 : p.value.type == kDataInt32 ? (LONG)p.value.i64 : 0;
                if (column == 0) {
                    up.score = ClampInt(value);
                    rated = true;
                } else {
                    up.details[column - 1] = ClampInt(value);
                }
                taken++;
                char item[24];
                sprintf_s(item, column ? " %d" : "%d:", ClampInt(value));
                strncat_s(text, item, _TRUNCATE);
            }
            if (!rated) {
                OverrideLog("!! leaderboards: view %lu written without its rating, skipped", def.id);
                continue;
            }
            OverrideLog("leaderboards: view %lu, %d value(s) to upload: %s", def.id, taken, text);
            Lock();
            g_uploads[index] = up;
            Unlock();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        OverrideLog("!! leaderboards: views written not laid out as expected");
    }
}

// ---- reading: enumerators ----

static DWORD BufferSize(const StatsEnum& e) {
    DWORD size = sizeof(XUSER_STATS_READ_RESULTS) + e.numSpecs * sizeof(XUSER_STATS_VIEW);
    for (int i = 0; i < e.numSpecs; i++)
        size += e.rows * (sizeof(XUSER_STATS_ROW) + e.specs[i].dwNumColumnIds * sizeof(XUSER_STATS_COLUMN));
    return size;
}

static StatsEnum* FindEnum(HANDLE h) {
    for (StatsEnum& e : g_enums)
        if (e.handle && e.handle == h) return &e;
    return nullptr;
}

static DWORD CreateEnum(const char* how, int request, int start, int end, uint64 user, bool empty, DWORD rows,
                        DWORD numSpecs, const void* specs, DWORD* cbBuffer, HANDLE* ph) {
    if (!ph || !cbBuffer || !specs || !numSpecs || numSpecs > (DWORD)kMaxSpecs || !rows || rows > (DWORD)kMaxRows)
        return ERROR_INVALID_PARAMETER;
    ViewRead* reads = (ViewRead*)calloc(numSpecs, sizeof(ViewRead));
    if (!reads) return ERROR_NOT_ENOUGH_MEMORY;
    Lock();
    StatsEnum* e = nullptr;
    for (StatsEnum& c : g_enums)
        if (!c.handle) {
            e = &c;
            break;
        }
    if (!e) {
        Unlock();
        free(reads);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    memset(e, 0, sizeof(*e));
    e->handle = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    e->request = request;
    e->start = start;
    e->end = end;
    e->user = user;
    e->empty = empty;
    e->rows = rows;
    e->numSpecs = (int)numSpecs;
    memcpy(e->specs, specs, numSpecs * sizeof(XUSER_STATS_SPEC));
    e->reads = reads;
    char views[64] = "";
    DWORD now = GetTickCount();
    int answered = 0;  // without Steam: kept from before, or past the board's end
    for (int i = 0; i < e->numSpecs; i++) {
        if (e->specs[i].dwNumColumnIds > 64) e->specs[i].dwNumColumnIds = 64;
        int v = reads[i].view = ViewIndex(e->specs[i].dwViewId);
        if (v < 0 || empty) {
            reads[i].started = reads[i].done = true;  // nothing to ask Steam
        } else if (Cached* c = CacheFind(v, request, start, end, user, now)) {
            reads[i] = c->data;
            answered++;
        } else if (request == kLeaderboardGlobal && Fresh(g_boards[v].totalTick, now) && start > g_boards[v].total) {
            reads[i].started = reads[i].done = true;
            reads[i].total = g_boards[v].total;
            answered++;
        }
        char item[12];
        sprintf_s(item, "%lu ", e->specs[i].dwViewId);
        strncat_s(views, item, _TRUNCATE);
    }
    *cbBuffer = BufferSize(*e);
    *ph = e->handle;
    Unlock();
    static LONG logged;
    if (InterlockedIncrement(&logged) <= 200)
        OverrideLog("leaderboards: read %s, rows %d..%d, views %s%s", how, start, end, views,
                    empty ? "(nothing to ask Steam)" : answered == e->numSpecs ? "(answered without Steam)" : "");
    return ERROR_SUCCESS;
}

static DWORD WINAPI My_XUserCreateStatsEnumeratorByRank(DWORD title, DWORD rankStart, DWORD rows, DWORD numSpecs,
                                                        const void* specs, DWORD* cbBuffer, HANDLE* ph) {
    int first = rankStart ? (int)rankStart : 1;
    return CreateEnum("by rank", kLeaderboardGlobal, first, first + (int)rows - 1, 0, false, rows, numSpecs, specs, cbBuffer, ph);
}

static DWORD WINAPI My_XUserCreateStatsEnumeratorByXuid(DWORD title, XUID pivot, DWORD rows, DWORD numSpecs,
                                                        const void* specs, DWORD* cbBuffer, HANDLE* ph) {
    DWORD account = (DWORD)pivot;
    if (account != LocalAccountId())  // Steam has no "around" for others: their own entry
        return CreateEnum("for a player", kRequestForUser, 0, 0, CSteamID::Individual(account).v, !account, rows, numSpecs,
                          specs, cbBuffer, ph);
    int before = ((int)rows - 1) / 2;
    return CreateEnum("around us", kLeaderboardGlobalAroundUser, -before, (int)rows - 1 - before, 0, false, rows, numSpecs,
                      specs, cbBuffer, ph);
}

// Lays the results out in the game's buffer (caller holds g_lock and has checked the size).
static void Fill(const StatsEnum& e, void* buffer) {
    BYTE* p = (BYTE*)buffer;
    XUSER_STATS_READ_RESULTS* results = (XUSER_STATS_READ_RESULTS*)p;
    p += sizeof(*results);
    XUSER_STATS_VIEW* views = (XUSER_STATS_VIEW*)p;
    p += e.numSpecs * sizeof(XUSER_STATS_VIEW);
    results->dwNumViews = e.numSpecs;
    results->pViews = views;
    XUID self = LocalXuid();
    for (int i = 0; i < e.numSpecs; i++) {
        const ViewRead& r = e.reads[i];
        const XUSER_STATS_SPEC& spec = e.specs[i];
        int count = r.count < (int)e.rows ? r.count : (int)e.rows;
        XUSER_STATS_ROW* rows = (XUSER_STATS_ROW*)p;
        p += count * sizeof(XUSER_STATS_ROW);
        views[i].dwViewId = spec.dwViewId;
        views[i].dwTotalViewRows = r.total;
        views[i].dwNumRows = count;
        views[i].pRows = count ? rows : nullptr;
        for (int k = 0; k < count; k++) {
            const Row& src = r.rows[k];
            XUSER_STATS_ROW& row = rows[k];
            memset(&row, 0, sizeof(row));
            DWORD account = (DWORD)src.steamId;
            row.xuid = account == LocalAccountId() ? self : kOnlineXuidBase | account;
            row.dwRank = src.rank;
            row.i64Rating = src.score;
            strcpy_s(row.szGamertag, src.name);
            row.dwNumColumns = spec.dwNumColumnIds;
            XUSER_STATS_COLUMN* cols = (XUSER_STATS_COLUMN*)p;
            p += spec.dwNumColumnIds * sizeof(XUSER_STATS_COLUMN);
            row.pColumns = spec.dwNumColumnIds ? cols : nullptr;
            for (DWORD c = 0; c < spec.dwNumColumnIds; c++) {
                WORD id = spec.rgwColumnIds[c];
                memset(&cols[c], 0, sizeof(cols[c]));
                cols[c].wColumnId = id;
                cols[c].Value.type = kDataInt64;
                cols[c].Value.i64 = id >= 1 && id <= kMaxColumns ? src.details[id - 1] : 0;
            }
        }
    }
}

// Caller holds g_lock. Returns what XEnumerate returns.
static DWORD Deliver(StatsEnum& e, void* buffer, DWORD cbBuffer, DWORD* items, XOVERLAPPED* ov) {
    if (e.delivered) {
        if (items) *items = 0;
        return CompleteOverlapped(ov, ERROR_NO_MORE_FILES, 0);
    }
    if (!buffer || cbBuffer < BufferSize(e)) {
        if (items) *items = 0;
        return CompleteOverlapped(ov, ERROR_INSUFFICIENT_BUFFER, 0);
    }
    Fill(e, buffer);
    e.delivered = true;
    if (items) *items = 1;
    return CompleteOverlapped(ov, ERROR_SUCCESS, 1);
}

// The game's XEnumerate for one of our handles (invites.cpp passes on what is not its own).
DWORD LeaderboardsEnumerate(void* h, void* buffer, DWORD cbBuffer, DWORD* items, XOVERLAPPED* ov, bool* ours) {
    Lock();
    StatsEnum* e = FindEnum(h);
    *ours = e != nullptr;
    if (!e) {
        Unlock();
        return ERROR_INVALID_HANDLE;
    }
    if (e->ready || e->delivered) {
        DWORD r = Deliver(*e, buffer, cbBuffer, items, ov);
        Unlock();
        return r;
    }
    e->waiting = true;
    e->buffer = buffer;
    e->cbBuffer = cbBuffer;
    e->ov = ov;
    if (ov) {
        ov->InternalLow = ERROR_IO_PENDING;
        Unlock();
        return ERROR_IO_PENDING;
    }
    HANDLE done = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    e->syncDone = done;
    Unlock();
    WaitForSingleObject(done, kSyncWaitMs);
    Lock();
    DWORD r = ERROR_INVALID_HANDLE;
    e = FindEnum(h);
    if (e) {
        e->waiting = false;
        e->syncDone = nullptr;
        e->ready = true;  // late Steam: what there is
        r = Deliver(*e, buffer, cbBuffer, items, nullptr);
    }
    Unlock();
    CloseHandle(done);
    return r;
}

bool LeaderboardsCloseHandle(void* h) {
    Lock();
    StatsEnum* e = FindEnum(h);
    if (!e) {
        Unlock();
        return false;
    }
    if (e->waiting && e->ov) CompleteOverlapped(e->ov, ERROR_CANCELLED, 0);
    if (e->syncDone) SetEvent(e->syncDone);
    CloseHandle(e->handle);
    free(e->reads);
    memset(e, 0, sizeof(*e));
    Unlock();
    return true;
}

// ---- Steam side (pump thread) ----

static bool NameKnown(const SteamApi& steam, uint64 id, char* out, size_t cap) {
    if ((DWORD)id == LocalAccountId()) {
        strncpy_s(out, cap, LocalGamertag(), _TRUNCATE);
        return true;
    }
    const char* name = steam.friends->GetFriendPersonaName(CSteamID(id));
    bool known = name && name[0] && strcmp(name, "[unknown]") != 0;
    if (known) SteamNameToGamertag(name, out, (unsigned)cap);
    if (!out[0]) strncpy_s(out, cap, "Player", _TRUNCATE);
    return known;
}

// All downloads in and the names there (or no longer awaited): hand the data to a waiting XEnumerate.
// Caller holds g_lock.
static void TryFinish(StatsEnum& e, const SteamApi& steam, DWORD now) {
    if (e.ready) return;
    for (int i = 0; i < e.numSpecs; i++)
        if (!e.reads[i].done) return;
    if (!e.namesUntil) e.namesUntil = now | 1;
    bool allNames = true;
    for (int i = 0; i < e.numSpecs; i++)
        for (int k = 0; k < e.reads[i].count; k++) {
            Row& row = e.reads[i].rows[k];
            row.name[0] = 0;
            if (!NameKnown(steam, row.steamId, row.name, sizeof(row.name))) allNames = false;
        }
    if (!allNames && (LONG)(now - e.namesUntil) < 0) return;
    e.ready = true;
    if (e.waiting) {
        e.waiting = false;
        if (e.ov) Deliver(e, e.buffer, e.cbBuffer, nullptr, e.ov);
        else if (e.syncDone) SetEvent(e.syncDone);
    }
}

static void OnFound(void* ctx, const void* result, bool failed) {
    int index = (int)(INT_PTR)ctx;
    const LeaderboardFindResult_t* r = (const LeaderboardFindResult_t*)result;
    bool found = !failed && r && r->m_bLeaderboardFound && r->m_hSteamLeaderboard;
    Lock();
    g_boards[index].finding = false;
    g_boards[index].failed = !found;
    g_boards[index].handle = found ? r->m_hSteamLeaderboard : 0;
    Unlock();
    if (found) OverrideLog("leaderboards: Steam board '%s' ready", kViews[index].board);
    else OverrideLog("!! leaderboards: Steam gave no board '%s' (find or create failed)", kViews[index].board);
}

static void OnUploaded(void* ctx, const void* result, bool failed) {
    int index = (int)(INT_PTR)ctx;
    const LeaderboardScoreUploaded_t* r = (const LeaderboardScoreUploaded_t*)result;
    if (failed || !r || !r->m_bSuccess) {
        OverrideLog("!! leaderboards: upload to '%s' failed", kViews[index].board);
        return;
    }
    Lock();
    CacheForget(index);  // our new score: what was kept for this board is old
    Unlock();
    OverrideLog("leaderboards: '%s' score %d uploaded, rank %d (was %d)", kViews[index].board, r->m_nScore,
                r->m_nGlobalRankNew, r->m_nGlobalRankPrevious);
}

struct DownloadCtx { HANDLE enumHandle; int read; };

static void OnDownloaded(void* ctx, const void* result, bool failed) {
    DownloadCtx* d = (DownloadCtx*)ctx;
    const LeaderboardScoresDownloaded_t* r = (const LeaderboardScoresDownloaded_t*)result;
    const SteamApi* steam = Steam();
    Lock();
    StatsEnum* e = FindEnum(d->enumHandle);
    if (e && d->read < e->numSpecs) {
        ViewRead& read = e->reads[d->read];
        read.done = true;
        read.count = 0;
        if (!failed && r && steam && steam->stats) {
            int n = r->m_cEntryCount < kMaxRows ? r->m_cEntryCount : kMaxRows;
            for (int i = 0; i < n; i++) {
                LeaderboardEntry_t entry = {};
                int details[kMaxColumns] = {};
                if (!steam->stats->GetDownloadedLeaderboardEntry(r->m_hSteamLeaderboardEntries, i, &entry, details, kMaxColumns))
                    continue;
                Row& row = read.rows[read.count++];
                memset(&row, 0, sizeof(row));
                row.steamId = entry.steamIDUser.v;
                row.rank = entry.nGlobalRank;
                row.score = entry.nScore;
                memcpy(row.details, details, sizeof(details));
                if ((DWORD)row.steamId != LocalAccountId()) steam->friends->RequestUserInformation(entry.steamIDUser, true);
            }
            read.total = steam->stats->GetLeaderboardEntryCount(r->m_hSteamLeaderboard);
            // Kept for the same question, and the board's size for pages past its end.
            DWORD now = GetTickCount() | 1;
            Cached* slot = &g_cache[0];
            for (Cached& c : g_cache) {
                if (!c.tick) {
                    slot = &c;
                    break;
                }
                if (now - c.tick > now - slot->tick) slot = &c;
            }
            slot->view = read.view;
            slot->request = e->request;
            slot->start = e->start;
            slot->end = e->end;
            slot->user = e->user;
            slot->tick = now;
            slot->data = read;
            if (read.view >= 0) {
                g_boards[read.view].total = read.total;
                g_boards[read.view].totalTick = now;
            }
        }
        static LONG logged;
        if (InterlockedIncrement(&logged) <= 200)
            OverrideLog("leaderboards: view %lu: %d row(s) of %d%s", e->specs[d->read].dwViewId, read.count, read.total,
                        failed ? " (Steam failed)" : "");
        if (steam) TryFinish(*e, *steam, GetTickCount());
    }
    Unlock();
    free(d);
}

void LeaderboardsPump(const SteamApi& steam) {
    if (!steam.stats) return;
    DWORD now = GetTickCount();
    int find[kViewCount], nFind = 0;
    struct { int view; Upload up; SteamLeaderboard_t board; } uploads[kViewCount];
    int nUp = 0;
    struct { DownloadCtx* ctx; SteamLeaderboard_t board; int request, start, end; uint64 user; } downloads[kMaxEnums * kMaxSpecs];
    int nDown = 0;

    Lock();
    bool need[kViewCount] = {};
    for (int v = 0; v < kViewCount; v++) need[v] = g_uploads[v].pending;
    for (StatsEnum& e : g_enums)
        if (e.handle)
            for (int i = 0; i < e.numSpecs; i++)
                if (!e.reads[i].started) need[e.reads[i].view] = true;
    for (int v = 0; v < kViewCount; v++) {
        Board& b = g_boards[v];
        if (need[v] && !b.handle && !b.finding && !b.failed) {
            b.finding = true;
            find[nFind++] = v;
        }
        if (b.handle && g_uploads[v].pending) {
            uploads[nUp].view = v;
            uploads[nUp].up = g_uploads[v];
            uploads[nUp++].board = b.handle;
            g_uploads[v].pending = false;
        }
        if (b.failed && g_uploads[v].pending) g_uploads[v].pending = false;  // no board, nowhere to put it
    }
    for (StatsEnum& e : g_enums) {
        if (!e.handle) continue;
        for (int i = 0; i < e.numSpecs; i++) {
            ViewRead& r = e.reads[i];
            if (r.started) continue;
            const Board& b = g_boards[r.view];
            if (b.failed) {
                r.started = r.done = true;
            } else if (b.handle) {
                DownloadCtx* ctx = (DownloadCtx*)malloc(sizeof(DownloadCtx));
                if (!ctx) continue;
                *ctx = {e.handle, i};
                r.started = true;
                downloads[nDown++] = {ctx, b.handle, e.request, e.start, e.end, e.user};
            }
        }
        TryFinish(e, steam, now);
    }
    Unlock();

    for (int i = 0; i < nFind; i++)
        SteamAsync(steam.stats->FindOrCreateLeaderboard(kViews[find[i]].board, kLeaderboardSortDescending, kLeaderboardDisplayNumeric),
                   LeaderboardFindResult_t::k_iCallback, sizeof(LeaderboardFindResult_t), OnFound, (void*)(INT_PTR)find[i]);
    for (int i = 0; i < nUp; i++)
        SteamAsync(steam.stats->UploadLeaderboardScore(uploads[i].board, kLeaderboardUploadForceUpdate, uploads[i].up.score,
                                                       uploads[i].up.details, kViews[uploads[i].view].columns),
                   LeaderboardScoreUploaded_t::k_iCallback, sizeof(LeaderboardScoreUploaded_t), OnUploaded,
                   (void*)(INT_PTR)uploads[i].view);
    for (int i = 0; i < nDown; i++) {
        CSteamID user(downloads[i].user);
        SteamAPICall_t call = downloads[i].request == kRequestForUser
                                  ? steam.stats->DownloadLeaderboardEntriesForUsers(downloads[i].board, &user, 1)
                                  : steam.stats->DownloadLeaderboardEntries(downloads[i].board, downloads[i].request,
                                                                            downloads[i].start, downloads[i].end);
        SteamAsync(call, LeaderboardScoresDownloaded_t::k_iCallback, sizeof(LeaderboardScoresDownloaded_t), OnDownloaded,
                   downloads[i].ctx);
    }
}

extern const Override kLeaderboardOverrides[] = {
    {5284, (void*)My_XUserCreateStatsEnumeratorByRank},
    {5286, (void*)My_XUserCreateStatsEnumeratorByXuid},
};
extern const int kLeaderboardOverrideCount = sizeof(kLeaderboardOverrides) / sizeof(kLeaderboardOverrides[0]);
