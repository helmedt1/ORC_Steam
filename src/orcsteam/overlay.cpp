// Over the game, in the look of its Umbrella menus (dark plates, red bars, narrow capitals); English, or Russian
// when Windows is in Russian:
// - who is talking: a plate with a red microphone square and the name of everyone whose voice is coming in right
//   now (and ours while we send), at the left. The game has its own voice icons only in the menus (lobby player
//   list 0x7255FF, squad menu 0x752AEB: VoiceChatIconPulse while the last voice message from a player is under
//   0.5 s old), nothing during a mission;
// - in the main menu, other players' games with a free place (sessions.cpp SessionsOpenGames), at the top right:
//   numbers on red squares (grey for a mission under way), taken places as red bars; Ctrl+number joins one;
// - the settings panel (settings_key, F10 by default): the orcsteam.ini options, changed with the arrow keys and
//   written to the file. Push-to-talk key, voice volume, who is talking and open games take effect at once, the
//   rest after a restart. While it is open the game gets no keyboard or mouse: the keyboard comes through
//   GetKeyboardState (0x9D4F83, 0x97AF98) and GetAsyncKeyState (0x9D4CA6), replaced in the exe's import table so
//   our own calls still see the keys; the mouse through DirectInput 8 (the exe only makes a GUID_SysMouse device),
//   whose GetDeviceState/GetDeviceData are hooked and emptied. Keys still held when the panel closes (Esc, F10)
//   stay hidden from the game until let go, or Esc would open the pause menu.
//
// Drawing: the game hands its IDirect3DDevice9 to XLiveInitializeEx (GFWL drew its own overlay with it);
// IDirect3DDevice9::Present (vtable 17) is hooked with MinHook and everything drawn just before the frame goes
// out. Only D3DPOOL_MANAGED textures and DrawPrimitiveUP, no D3DX: the game calls XLiveOnResetDevice only after
// its Reset (0x9EDDA1), so anything in the default pool would make that Reset fail. Each piece of text is a
// texture made with GDI, cached by its text until the screen height changes; plates are untextured quads.
//
// Settings ([orcsteam] in orcsteam.ini): voice_overlay=0 hides who is talking (voice=0 too); menu_games=0 hides
// the open games; settings_key=<key> opens the settings panel (as voice_key: F10, F1..F12, a letter, 0x..).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "../../third_party/minhook/include/MinHook.h"
#include "overrides.h"

static const int kMaxTalkLines = 8;
static const int kMaxCache = 96;
static const int kTextMax = 96;
static const int kPresentIndex = 17;
static const float kLeft = 0.015f, kTop = 0.30f;      // who is talking, of the screen
static const float kRight = 0.015f, kGamesTop = 0.06f;  // open games
static const int kMinTextPx = 12;
static const int kScreenPerTextPx = 60;  // text height = screen height / this
// Text like the game's HUD text: white with a dark outline (its fontoutlined shader).
static const float kOutlineAlpha = 0.85f, kTextShade = 0.92f;
// Panel colours (ARGB) and the most places drawn as bars.
static const DWORD kWhite = 0xFFFFFFFF, kPlate = 0xDC141618, kPlateEdge = 0xFF3A3D40, kRule = 0xFF2C2F31,
                   kRed = 0xFFB3201F, kRedText = 0xFFE04440, kGrey = 0xFFA8A8A8, kHint = 0xFF8C8C8C, kPipEmpty = 0xFF6B6B6B,
                   kUnderWay = 0xFF55585C, kSelected = 0xFF26292C, kShade = 0xA0000000;
static const int kMaxPips = 8;

struct Strings {
    const wchar_t *title, *tag, *campaign, *versus, *game, *underWay, *hint, *settingsHint, *none, *joining;
    const wchar_t *settings, *settingsTag, *voiceSection, *gameSection, *on, *off, *openMic, *pressKey, *help, *keyHelp,
        *restart, *restartNow;
};
static const Strings kEnglish = {
    L"OPEN OPERATIONS", L"U.S.S. // %d", L"CAMPAIGN", L"VERSUS", L"GAME", L"IN PROGRESS",
    L"CTRL + NUMBER TO JOIN   \x00B7   %hs SETTINGS", L"%hs SETTINGS", L"NO OPEN GAMES RIGHT NOW", L"JOINING %hs...",
    L"ORCSTEAM SETTINGS", L"U.S.S. // CONFIG", L"VOICE CHAT", L"GAME", L"ON", L"OFF", L"OPEN MIC", L"PRESS A KEY...",
    L"UP/DOWN SELECT   LEFT/RIGHT CHANGE   ENTER SET KEY   ESC CLOSE", L"ESC CANCEL   BACKSPACE OPEN MIC",
    L"* AFTER RESTARTING THE GAME", L"RESTART THE GAME TO APPLY *"};
static const Strings kRussian = {
    L"ОТКРЫТЫЕ ОПЕРАЦИИ", L"U.S.S. // %d", L"КАМПАНИЯ", L"VERSUS", L"ИГРА", L"ИДЁТ",
    L"CTRL + НОМЕР — ВОЙТИ   \x00B7   %hs — НАСТРОЙКИ", L"%hs — НАСТРОЙКИ", L"СЕЙЧАС НЕТ ОТКРЫТЫХ ИГР", L"ВХОД К %hs...",
    L"НАСТРОЙКИ ORCSTEAM", L"U.S.S. // CONFIG", L"ГОЛОСОВОЙ ЧАТ", L"ИГРА", L"ВКЛ", L"ВЫКЛ", L"ОТКРЫТЫЙ МИКРОФОН",
    L"НАЖМИТЕ КЛАВИШУ...", L"ВВЕРХ/ВНИЗ — ВЫБОР   ВЛЕВО/ВПРАВО — ИЗМЕНИТЬ   ENTER — КЛАВИША   ESC — ЗАКРЫТЬ",
    L"ESC — ОТМЕНА   BACKSPACE — ОТКРЫТЫЙ МИКРОФОН", L"* ПОСЛЕ ПЕРЕЗАПУСКА ИГРЫ", L"ПЕРЕЗАПУСТИТЕ ИГРУ, ЧТОБЫ ПРИМЕНИТЬ *"};
static const Strings* g_strings = &kEnglish;

// What the settings panel offers; live: takes effect at once, else after a restart (marked *). The panel's
// ranges are narrower than what orcsteam.ini takes by hand (voice_volume 0-400, fov 50-200): louder voices only
// clip, and a wider view than 150% bends the picture. A value from the file outside them is shown as it is.
enum Kind { kToggle, kNumber, kKey };
struct Setting { const char* key; Kind kind; int def, min, max, step; bool live; const wchar_t *en, *ru; };
static const Setting kSettings[] = {
    {"voice", kToggle, 1, 0, 1, 1, false, L"VOICE CHAT", L"ГОЛОСОВОЙ ЧАТ"},
    {"voice_key", kKey, 0, 0, 0, 0, true, L"PUSH-TO-TALK KEY", L"КНОПКА РАЦИИ (PUSH-TO-TALK)"},
    {"voice_volume", kNumber, 100, 0, 200, 10, true, L"VOICE VOLUME", L"ГРОМКОСТЬ ГОЛОСОВ"},
    {"voice_overlay", kToggle, 1, 0, 1, 1, true, L"SHOW WHO IS TALKING", L"ПОКАЗЫВАТЬ, КТО ГОВОРИТ"},
    {"voice_spatial", kToggle, 1, 0, 1, 1, false, L"POSITIONAL VOICE", L"ОБЪЁМНЫЙ ГОЛОС"},
    {"voice_radio", kToggle, 1, 0, 1, 1, false, L"RADIO FOR FAR ALLIES", L"РАЦИЯ ДЛЯ ДАЛЬНИХ СОЮЗНИКОВ"},
    {"voice_reverb", kToggle, 1, 0, 1, 1, false, L"ECHO OF THE PLACE", L"ЭХО ПОМЕЩЕНИЙ"},
    {"voice_enemy", kToggle, 1, 0, 1, 1, false, L"HEAR ENEMIES CLOSE BY", L"СЛЫШАТЬ ВРАГОВ РЯДОМ"},
    {"menu_games", kToggle, 1, 0, 1, 1, true, L"OPEN GAMES IN THE MENU", L"ОТКРЫТЫЕ ИГРЫ В МЕНЮ"},
    {"fov", kNumber, 100, 75, 150, 5, false, L"FIELD OF VIEW", L"УГОЛ ОБЗОРА"},
    {"sprint_zoom", kToggle, 1, 0, 1, 1, false, L"ZOOM OUT WHEN SPRINTING", L"ОТДАЛЕНИЕ КАМЕРЫ ПРИ БЕГЕ"},
    {"sprint_wobble", kToggle, 1, 0, 1, 1, false, L"CAMERA SHAKE WHEN SPRINTING", L"ТРЯСКА КАМЕРЫ ПРИ БЕГЕ"},
    {"bloom", kToggle, 1, 0, 1, 1, false, L"BLOOM", L"СВЕЧЕНИЕ (BLOOM)"},
    {"skip_intro", kToggle, 0, 0, 1, 1, false, L"SKIP THE INTRO LOGOS", L"ПРОПУСК ЗАСТАВОК"},
    {"nemesis", kToggle, 0, 0, 1, 1, false, L"NEMESIS MODE (VERSUS)", L"РЕЖИМ NEMESIS (VERSUS)"},
};
static const int kSettingCount = sizeof(kSettings) / sizeof(kSettings[0]);
static const int kVoiceSettings = 8;  // the first ones; the rest are under "GAME"
static const DWORD kWriteAfterMs = 500;  // a held arrow key writes the file once it is let go

typedef HRESULT(__stdcall* PresentFn)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
static PresentFn g_origPresent;
static volatile LONG g_installed;
static bool g_voiceOn, g_talkOn, g_gamesOn;
static int g_menuKey = VK_F10;
static char g_menuKeyName[16] = "F10";

enum Style { kPlain, kMic, kIcon };  // kIcon: only the microphone
struct Line { wchar_t text[kTextMax]; Style style; int textPx; IDirect3DTexture9* tex; int w, h; DWORD used; };
static Line g_lines[kMaxCache];  // render thread only

struct Item { wchar_t text[kTextMax]; Style style; };

struct Vertex { float x, y, z, rhw; DWORD color; float u, v; };
static const DWORD kFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

// The settings panel (render thread; g_menuOpen also read by the input hooks).
static volatile bool g_menuOpen;
static bool g_capture, g_valuesRead;
static int g_selected;
static int g_values[kSettingCount], g_running[kSettingCount];  // g_running: what the game started with
static bool g_dirty[kSettingCount];
static DWORD g_changedTick;
static BYTE g_wasDown[256];
static volatile BYTE g_hidden[256];  // held when the panel closed: not shown to the game until let go

// A narrow face like the game's HUD (Bahnschrift, Windows 10/11), else Segoe UI.
static HFONT TextFont(HDC dc, int px) {
    HFONT font = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Bahnschrift SemiCondensed");
    wchar_t face[LF_FACESIZE] = {};
    HGDIOBJ old = SelectObject(dc, font);
    GetTextFaceW(dc, LF_FACESIZE, face);
    SelectObject(dc, old);
    if (!_wcsnicmp(face, L"Bahnschrift", 11)) return font;
    DeleteObject(font);
    return CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

// GDI: microphone and text in white on black; that coverage, widened by a pixel or two, is the outline.
static bool MakeLine(IDirect3DDevice9* dev, Line& line) {
    int px = line.textPx, pad = px / 4, edge = px >= 24 ? 2 : 1;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HFONT text = TextFont(dc, px);
    // Microphone glyph U+E720 of Segoe MDL2 Assets (Windows 10/11); elsewhere a dot.
    HFONT icons = CreateFontW(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
    wchar_t face[LF_FACESIZE] = {};
    SelectObject(dc, icons);
    GetTextFaceW(dc, LF_FACESIZE, face);
    bool mdl2 = !_wcsicmp(face, L"Segoe MDL2 Assets");
    const wchar_t* icon = mdl2 ? L"\xE720" : L"\x25CF";
    if (!mdl2) SelectObject(dc, text);
    SIZE iconSize = {}, textSize = {};
    bool withIcon = line.style == kMic || line.style == kIcon;
    if (withIcon) GetTextExtentPoint32W(dc, icon, 1, &iconSize);
    SelectObject(dc, text);
    GetTextExtentPoint32W(dc, line.text, (int)wcslen(line.text), &textSize);
    if (!line.text[0]) textSize.cx = 0;
    int textX = edge + (withIcon ? iconSize.cx + (line.text[0] ? pad : 0) : 0);
    int w = textX + textSize.cx + edge, h = (textSize.cy > iconSize.cy ? textSize.cy : iconSize.cy) + edge * 2;

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)w * h * 4);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        if (withIcon) {
            SelectObject(dc, mdl2 ? icons : text);
            TextOutW(dc, edge, (h - iconSize.cy) / 2, icon, 1);
        }
        SelectObject(dc, text);
        TextOutW(dc, textX, (h - textSize.cy) / 2, line.text, (int)wcslen(line.text));
        GdiFlush();
        IDirect3DTexture9* tex = nullptr;
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr)) &&
            SUCCEEDED(tex->LockRect(0, &lr, nullptr, 0))) {
            const DWORD* src = (const DWORD*)bits;
            for (int y = 0; y < h; y++) {
                DWORD* dst = (DWORD*)((BYTE*)lr.pBits + (size_t)y * lr.Pitch);
                for (int x = 0; x < w; x++) {
                    float t = ((src[(size_t)y * w + x] >> 16) & 0xFF) / 255.0f, o = t;
                    for (int dy = -edge; dy <= edge; dy++)
                        for (int dx = -edge; dx <= edge; dx++) {
                            int sx = x + dx, sy = y + dy;
                            if (sx < 0 || sy < 0 || sx >= w || sy >= h) continue;
                            float c = ((src[(size_t)sy * w + sx] >> 16) & 0xFF) / 255.0f;
                            if (c > o) o = c;
                        }
                    // white text over its dark outline
                    float a = t + (1 - t) * o * kOutlineAlpha;
                    float c = a > 0 ? kTextShade * t / a : 0;
                    DWORD v = (DWORD)(c * 255);
                    dst[x] = ((DWORD)(a * 255) << 24) | (v << 16) | (v << 8) | v;
                }
            }
            tex->UnlockRect(0);
            line.tex = tex;
            line.w = w;
            line.h = h;
            ok = true;
        } else if (tex) {
            tex->Release();
        }
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
    }
    DeleteObject(text);
    DeleteObject(icons);
    DeleteDC(dc);
    return ok;
}

static Line* LineFor(IDirect3DDevice9* dev, const Item& item, int textPx, DWORD now) {
    Line* slot = nullptr;
    for (Line& l : g_lines)
        if (l.tex && l.style == item.style && l.textPx == textPx && !wcscmp(l.text, item.text)) {
            l.used = now;
            return &l;
        }
    slot = &g_lines[0];  // a free line, else the one unused longest
    for (Line& l : g_lines) {
        if (!l.tex) {
            slot = &l;
            break;
        }
        if (now - l.used > now - slot->used) slot = &l;
    }
    if (slot->tex) slot->tex->Release();
    *slot = {};
    wcscpy_s(slot->text, item.text);
    slot->style = item.style;
    slot->textPx = textPx;
    slot->used = now;
    return MakeLine(dev, *slot) ? slot : nullptr;
}

static Line* TextLine(IDirect3DDevice9* dev, const wchar_t* text, int textPx, DWORD now, Style style = kPlain) {
    Item item = {};
    wcsncpy_s(item.text, text, _TRUNCATE);
    item.style = style;
    return LineFor(dev, item, textPx, now);
}

static void BeginOverlay(IDirect3DDevice9* dev) {
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(kFvf);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
}

// A line's texture with its top left at (x, y), tinted by color.
static void DrawLine(IDirect3DDevice9* dev, const Line& l, float x, float y, DWORD color) {
    float x0 = (float)(int)x - 0.5f, y0 = (float)(int)y - 0.5f, x1 = x0 + l.w, y1 = y0 + l.h;  // texels on pixels
    Vertex quad[4] = {
        {x0, y0, 0, 1, color, 0, 0},
        {x1, y0, 0, 1, color, 1, 0},
        {x0, y1, 0, 1, color, 0, 1},
        {x1, y1, 0, 1, color, 1, 1},
    };
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    dev->SetTexture(0, l.tex);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));
}

// A solid rectangle, edges on whole pixels.
static void DrawRect(IDirect3DDevice9* dev, float x0, float y0, float x1, float y1, DWORD color) {
    x0 = (float)(int)(x0 + 0.5f) - 0.5f;
    y0 = (float)(int)(y0 + 0.5f) - 0.5f;
    x1 = (float)(int)(x1 + 0.5f) - 0.5f;
    y1 = (float)(int)(y1 + 0.5f) - 0.5f;
    Vertex quad[4] = {
        {x0, y0, 0, 1, color, 0, 0},
        {x1, y0, 0, 1, color, 1, 0},
        {x0, y1, 0, 1, color, 0, 1},
        {x1, y1, 0, 1, color, 1, 1},
    };
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
    dev->SetTexture(0, nullptr);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));
}

static void DrawFrame(IDirect3DDevice9* dev, float x0, float y0, float x1, float y1, DWORD color) {
    DrawRect(dev, x0, y0, x1, y0 + 1, color);
    DrawRect(dev, x0, y1 - 1, x1, y1, color);
    DrawRect(dev, x0, y0 + 1, x0 + 1, y1 - 1, color);
    DrawRect(dev, x1 - 1, y0 + 1, x1, y1 - 1, color);
}

// A dark plate with its edge and a red bar on top (thickness bar).
static void DrawPlate(IDirect3DDevice9* dev, float x0, float y0, float x1, float y1, float bar) {
    DrawRect(dev, x0, y0, x1, y1, kPlate);
    DrawFrame(dev, x0, y0, x1, y1, kPlateEdge);
    DrawRect(dev, x0, y0, x1, y0 + bar, kRed);
}

static float BarFor(int px) { return px >= 18 ? 3.0f : 2.0f; }
static int SmallPx(int px) { return px * 3 / 4 < kMinTextPx ? kMinTextPx : px * 3 / 4; }

// ---- who is talking ----

// One plate per talker, from (x, y) down: [microphone on a red square] name.
static void DrawTalkers(IDirect3DDevice9* dev, const Item* talk, int count, int px, float x, float y, DWORD now) {
    Line* mic = TextLine(dev, L"", px, now, kIcon);
    float pad = px * 0.55f, gap = px * 0.3f, edge = BarFor(px);
    for (int i = 0; i < count; i++) {
        Line* name = LineFor(dev, talk[i], px, now);
        if (!name) continue;
        float h = name->h + px * 0.3f;
        float w = h + pad + name->w + pad;
        DrawRect(dev, x, y, x + w, y + h, kPlate);
        DrawFrame(dev, x, y, x + w, y + h, kPlateEdge);
        DrawRect(dev, x, y, x + h, y + h, kRed);
        DrawRect(dev, x + h, y, x + h + edge * 0.5f, y + h, kRedText);
        if (mic) DrawLine(dev, *mic, x + (h - mic->w) / 2.0f, y + (h - mic->h) / 2.0f, kWhite);
        DrawLine(dev, *name, x + h + pad, y + (h - name->h) / 2.0f, kWhite);
        y += h + gap;
    }
}

// ---- open games ----

// What the menu panel shows; count -1: not in the menus, no panel.
struct Panel { int count; BrowseGame games[kBrowseMax]; char joining[16]; };

// The open games panel; right: its right edge. Title and "U.S.S. // N" over a rule, then per game
// [number] host  MODE  places; with no games (or while joining) one status line instead; hints at the bottom.
static void DrawGames(IDirect3DDevice9* dev, const Panel& p, int px, float right, float top, DWORD now) {
    const Strings& s = *g_strings;
    int smallPx = SmallPx(px);
    wchar_t buf[kTextMax];
    Line* title = TextLine(dev, s.title, px, now);
    if (!title) return;
    if (p.joining[0]) wcscpy_s(buf, L"U.S.S.");
    else swprintf_s(buf, s.tag, p.count);
    Line* tag = TextLine(dev, buf, smallPx, now);

    int n = p.joining[0] ? 0 : p.count;
    Line *nums[kBrowseMax] = {}, *names[kBrowseMax] = {}, *modes[kBrowseMax] = {};
    float nameW = 0, modeW = 0, rowH = 0;
    int pips = 0;
    for (int i = 0; i < n; i++) {
        const BrowseGame& g = p.games[i];
        swprintf_s(buf, L"%d", i + 1);
        nums[i] = TextLine(dev, buf, smallPx, now);
        swprintf_s(buf, L"%hs", g.host);
        names[i] = TextLine(dev, buf, px, now);
        const wchar_t* mode = g.mode == 0 ? s.campaign : g.mode == 1 ? s.versus : s.game;
        if (g.started) swprintf_s(buf, L"%s \x00B7 %s", mode, s.underWay);
        else wcscpy_s(buf, mode);
        modes[i] = TextLine(dev, buf, smallPx, now);
        if (names[i] && names[i]->w > nameW) nameW = (float)names[i]->w;
        if (names[i] && names[i]->h > rowH) rowH = (float)names[i]->h;
        if (modes[i] && modes[i]->w > modeW) modeW = (float)modes[i]->w;
        int slots = g.slots > kMaxPips ? kMaxPips : (int)g.slots;
        if (slots > pips) pips = slots;
    }
    Line* status = nullptr;
    if (p.joining[0]) {
        swprintf_s(buf, s.joining, p.joining);
        status = TextLine(dev, buf, px, now);
    } else if (!n) {
        status = TextLine(dev, s.none, smallPx, now);
    }
    swprintf_s(buf, n ? s.hint : s.settingsHint, g_menuKeyName);
    _wcsupr_s(buf);
    Line* hint = p.joining[0] ? nullptr : TextLine(dev, buf, smallPx, now);

    float pad = px * 0.7f, gap = px * 0.6f, bar = BarFor(px), rowGap = px * 0.35f;
    float pipW = px * 0.36f, pipH = px * 0.6f, pipGap = px * 0.16f;
    float pipsW = pips ? pips * (pipW + pipGap) - pipGap : 0;
    float rowW = n ? rowH + gap + nameW + gap + modeW + gap + pipsW : 0;
    float w = title->w + (tag ? gap * 2 + tag->w : 0);
    if (rowW > w) w = rowW;
    if (status && status->w > w) w = (float)status->w;
    if (hint && hint->w > w) w = (float)hint->w;
    w += pad * 2;

    float x0 = right - w, x1 = right;
    float headY = top + bar + pad * 0.5f;
    float rule1 = headY + title->h + pad * 0.4f;
    float bodyY = rule1 + 1 + pad * 0.6f;
    float bodyH = n ? n * rowH + (n - 1) * rowGap : status ? (float)status->h : 0;
    float rule2 = bodyY + bodyH + pad * 0.6f;
    float bottom = hint ? rule2 + 1 + pad * 0.35f + hint->h + pad * 0.45f : rule2;

    DrawPlate(dev, x0, top, x1, bottom, bar);
    DrawLine(dev, *title, x0 + pad, headY, kWhite);
    if (tag) DrawLine(dev, *tag, x1 - pad - tag->w, headY + (title->h - tag->h) / 2.0f, kRedText);
    DrawRect(dev, x0 + 1, rule1, x1 - 1, rule1 + 1, kRule);

    for (int i = 0; i < n; i++) {
        const BrowseGame& g = p.games[i];
        float y = bodyY + i * (rowH + rowGap), x = x0 + pad;
        DrawRect(dev, x, y, x + rowH, y + rowH, g.started ? kUnderWay : kRed);
        if (nums[i]) DrawLine(dev, *nums[i], x + (rowH - nums[i]->w) / 2.0f, y + (rowH - nums[i]->h) / 2.0f, kWhite);
        x += rowH + gap;
        if (names[i]) DrawLine(dev, *names[i], x, y + (rowH - names[i]->h) / 2.0f, g.started ? kGrey : kWhite);
        x += nameW + gap;
        if (modes[i]) DrawLine(dev, *modes[i], x, y + (rowH - modes[i]->h) / 2.0f, kGrey);
        x += modeW + gap;
        int slots = g.slots > kMaxPips ? kMaxPips : (int)g.slots;
        float py = y + (rowH - pipH) / 2.0f;
        for (int j = 0; j < slots; j++, x += pipW + pipGap) {
            if (j < (int)g.filled) DrawRect(dev, x, py, x + pipW, py + pipH, g.started ? kGrey : kRed);
            else DrawFrame(dev, x, py, x + pipW, py + pipH, kPipEmpty);
        }
    }
    if (status) DrawLine(dev, *status, x0 + pad, bodyY, p.joining[0] ? kWhite : kHint);
    if (hint) {
        DrawRect(dev, x0 + 1, rule2, x1 - 1, rule2 + 1, kRule);
        DrawLine(dev, *hint, x0 + pad, rule2 + 1 + pad * 0.35f, kHint);
    }
}

// ---- settings: values ----

static bool IsOn(const Setting& s, int raw) { return s.def ? raw != 0 : raw == 1; }  // as each option reads it

static int ReadValue(const Setting& s) {
    if (s.kind == kKey) {
        char name[32];
        OrcsteamIniString(s.key, "", name, sizeof(name));
        int vk = OrcsteamParseKey(name);
        return vk < 0 ? 0 : vk;
    }
    int raw = OrcsteamIniInt(s.key, s.def);
    if (s.kind == kToggle) return IsOn(s, raw) ? 1 : 0;
    return raw;  // as the option uses it, even outside the panel's range
}

static void ReadValues() {
    for (int i = 0; i < kSettingCount; i++) {
        g_values[i] = ReadValue(kSettings[i]);
        if (!g_valuesRead) g_running[i] = g_values[i];
        g_dirty[i] = false;
    }
    g_valuesRead = true;
}

// Unwritten changes go to orcsteam.ini; the live ones take effect.
static void WriteValues() {
    bool voice = false;
    for (int i = 0; i < kSettingCount; i++) {
        if (!g_dirty[i]) continue;
        g_dirty[i] = false;
        const Setting& s = kSettings[i];
        char value[32];
        if (s.kind == kKey) OrcsteamKeyName(g_values[i], value, sizeof(value));
        else _snprintf_s(value, _TRUNCATE, "%d", g_values[i]);
        OrcsteamIniSet(s.key, value);
        if (!strcmp(s.key, "voice_key") || !strcmp(s.key, "voice_volume")) voice = true;
        if (!strcmp(s.key, "voice_overlay")) g_talkOn = g_voiceOn && g_values[i];
        if (!strcmp(s.key, "menu_games")) g_gamesOn = g_values[i] != 0;
    }
    if (voice) VoiceReloadSettings();
}

static void Change(int i, int dir, DWORD now) {
    const Setting& s = kSettings[i];
    int v = g_values[i];
    if (s.kind == kToggle) {
        v = !v;
    } else if (s.kind == kNumber) {
        if ((v >= s.max && dir > 0) || (v <= s.min && dir < 0)) return;  // a value outside the range only comes back in
        v += dir * s.step;
        v = v < s.min ? s.min : v > s.max ? s.max : v;
    } else {
        return;
    }
    if (v == g_values[i]) return;
    g_values[i] = v;
    g_dirty[i] = true;
    g_changedTick = now | 1;
}

static bool RestartPending() {
    for (int i = 0; i < kSettingCount; i++)
        if (!kSettings[i].live && g_values[i] != g_running[i]) return true;
    return false;
}

// What a value shows: ON/OFF, 120%, the key or "OPEN MIC".
static void ValueText(int i, wchar_t* out, size_t cap) {
    const Setting& s = kSettings[i];
    const Strings& t = *g_strings;
    if (s.kind == kToggle) {
        wcsncpy_s(out, cap, g_values[i] ? t.on : t.off, _TRUNCATE);
    } else if (s.kind == kNumber) {
        _snwprintf_s(out, cap, _TRUNCATE, L"%d%%", g_values[i]);
    } else if (!g_values[i]) {
        wcsncpy_s(out, cap, t.openMic, _TRUNCATE);
    } else {
        char name[32];
        OrcsteamKeyName(g_values[i], name, sizeof(name));
        wchar_t keyText[32] = {};
        if (!strncmp(name, "0x", 2))  // a key without a short name: as Windows calls it
            GetKeyNameTextW((LONG)(MapVirtualKeyW(g_values[i], MAPVK_VK_TO_VSC) << 16), keyText, 32);
        if (keyText[0]) wcsncpy_s(out, cap, keyText, _TRUNCATE);
        else _snwprintf_s(out, cap, _TRUNCATE, L"%hs", name);
        _wcsupr_s(out, cap);
    }
}

// ---- settings: keys ----

static bool OurWindowInFront() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

static bool KeyDown(int vk, bool front) { return front && (GetAsyncKeyState(vk) & 0x8000); }

static bool Pressed(int vk, bool front) {
    bool down = KeyDown(vk, front), went = down && !g_wasDown[vk];
    g_wasDown[vk] = down;
    return went;
}

// Pressed, and again and again while held (arrows).
static bool PressedRepeat(int vk, bool front, DWORD now) {
    static DWORD next[256];
    bool down = KeyDown(vk, front), fire = false;
    if (down && !g_wasDown[vk]) {
        fire = true;
        next[vk] = now + 400;
    } else if (down && (LONG)(now - next[vk]) >= 0) {
        fire = true;
        next[vk] = now + 70;
    }
    g_wasDown[vk] = down;
    return fire;
}

static void RememberHeldKeys(bool front) {
    for (int vk = 1; vk < 256; vk++) g_wasDown[vk] = KeyDown(vk, front);
}

static void SetMenuOpen(bool open, bool front) {
    if (open) {
        ReadValues();
        g_capture = false;
        RememberHeldKeys(front);
        OverrideLog("settings: panel opened");
    } else {
        WriteValues();
        for (int vk = 1; vk < 256; vk++) g_hidden[vk] = (GetAsyncKeyState(vk) & 0x8000) ? 1 : 0;
    }
    g_menuOpen = open;
}

// Render thread, every frame.
static void MenuInput(DWORD now) {
    bool front = OurWindowInFront();
    if (!g_menuOpen) {
        if (Pressed(g_menuKey, front)) SetMenuOpen(true, front);
        return;
    }
    if (g_changedTick && (LONG)(now - g_changedTick) >= (LONG)kWriteAfterMs) {  // g_changedTick is now | 1
        g_changedTick = 0;
        WriteValues();
    }
    if (!front) return;
    if (g_capture) {  // the next key pressed becomes push-to-talk
        for (int vk = 1; vk < 256; vk++) {
            if (vk == VK_LBUTTON || vk == VK_RBUTTON || (vk >= VK_LSHIFT && vk <= VK_RMENU)) continue;  // Shift, not LShift
            if (!Pressed(vk, front)) continue;
            // the panel's own keys would talk while it is used, and the settings key would open it: wait for another
            if (vk == g_menuKey || vk == VK_RETURN || (vk >= VK_LEFT && vk <= VK_DOWN)) continue;
            if (vk != VK_ESCAPE) {
                g_values[g_selected] = vk == VK_BACK || vk == VK_DELETE ? 0 : vk;
                g_dirty[g_selected] = true;
                WriteValues();
            }
            g_capture = false;
            RememberHeldKeys(front);
            break;
        }
        return;
    }
    if (Pressed(VK_ESCAPE, front) || Pressed(g_menuKey, front)) {
        SetMenuOpen(false, front);
        return;
    }
    if (PressedRepeat(VK_UP, front, now)) g_selected = (g_selected + kSettingCount - 1) % kSettingCount;
    if (PressedRepeat(VK_DOWN, front, now)) g_selected = (g_selected + 1) % kSettingCount;
    if (PressedRepeat(VK_LEFT, front, now)) Change(g_selected, -1, now);
    if (PressedRepeat(VK_RIGHT, front, now)) Change(g_selected, 1, now);
    if (Pressed(VK_RETURN, front) | Pressed(VK_SPACE, front)) {
        if (kSettings[g_selected].kind == kKey) {
            g_capture = true;
            RememberHeldKeys(front);
        } else {
            Change(g_selected, 1, now);
        }
    }
}

// ---- settings: drawing ----

// In the middle of the screen over a shade: title, then the two sections of label ... value rows, then help.
static void DrawSettings(IDirect3DDevice9* dev, int px, float screenW, float screenH, DWORD now) {
    const Strings& s = *g_strings;
    bool ru = g_strings == &kRussian;
    int smallPx = SmallPx(px);
    wchar_t buf[kTextMax];
    Line* title = TextLine(dev, s.settings, px, now);
    if (!title) return;
    Line* tag = TextLine(dev, s.settingsTag, smallPx, now);
    Line* sections[2] = {TextLine(dev, s.voiceSection, smallPx, now), TextLine(dev, s.gameSection, smallPx, now)};
    Line *labels[kSettingCount] = {}, *values[kSettingCount] = {};
    float labelW = 0, valueW = px * 7.0f, rowH = 0;
    for (int i = 0; i < kSettingCount; i++) {
        const Setting& set = kSettings[i];
        _snwprintf_s(buf, _TRUNCATE, L"%s%s", ru ? set.ru : set.en, set.live ? L"" : L" *");
        labels[i] = TextLine(dev, buf, px, now);
        wchar_t value[48];
        if (g_capture && i == g_selected) wcscpy_s(value, s.pressKey);
        else ValueText(i, value, 48);
        if (i == g_selected && !g_capture && set.kind != kKey) _snwprintf_s(buf, _TRUNCATE, L"<   %s   >", value);
        else wcscpy_s(buf, value);
        values[i] = TextLine(dev, buf, px, now);
        if (labels[i] && labels[i]->w > labelW) labelW = (float)labels[i]->w;
        if (labels[i] && labels[i]->h > rowH) rowH = (float)labels[i]->h;
        if (values[i] && values[i]->w > valueW) valueW = (float)values[i]->w;
    }
    Line* help = TextLine(dev, g_capture ? s.keyHelp : s.help, smallPx, now);
    bool pending = RestartPending();
    Line* restart = TextLine(dev, pending ? s.restartNow : s.restart, smallPx, now);

    float pad = px * 0.9f, gap = px * 2.0f, bar = BarFor(px), rowPad = px * 0.15f;
    float w = labelW + gap + valueW;
    float headW = (float)(title->w + (tag ? px + tag->w : 0));
    if (headW > w) w = headW;
    if (help && help->w > w) w = (float)help->w;
    if (restart && restart->w > w) w = (float)restart->w;
    w += pad * 2;
    float line = rowH + rowPad * 2, sectionH = (sections[0] ? sections[0]->h : 0) + px * 0.3f;
    float h = bar + pad * 0.6f + title->h + pad * 0.5f + 1 + pad * 0.3f + 2 * sectionH + kSettingCount * line + pad * 0.5f +
              1 + pad * 0.4f + (help ? help->h : 0) + px * 0.2f + (restart ? restart->h : 0) + pad * 0.6f;
    float x0 = (float)(int)((screenW - w) / 2), y0 = (float)(int)((screenH - h) / 2), x1 = x0 + w;

    DrawRect(dev, 0, 0, screenW, screenH, kShade);
    DrawPlate(dev, x0, y0, x1, y0 + h, bar);
    float y = y0 + bar + pad * 0.6f;
    DrawLine(dev, *title, x0 + pad, y, kWhite);
    if (tag) DrawLine(dev, *tag, x1 - pad - tag->w, y + (title->h - tag->h) / 2.0f, kRedText);
    y += title->h + pad * 0.5f;
    DrawRect(dev, x0 + 1, y, x1 - 1, y + 1, kRule);
    y += 1 + pad * 0.3f;
    for (int i = 0; i < kSettingCount; i++) {
        if (i == 0 || i == kVoiceSettings) {
            Line* section = sections[i ? 1 : 0];
            if (section) DrawLine(dev, *section, x0 + pad, y + px * 0.15f, kRedText);
            y += sectionH;
        }
        if (i == g_selected) {
            DrawRect(dev, x0 + 1, y, x1 - 1, y + line, kSelected);
            DrawRect(dev, x0 + 1, y, x0 + 1 + bar, y + line, kRed);
        }
        bool dim = !kSettings[i].live && g_values[i] != g_running[i];  // waits for a restart
        if (labels[i]) DrawLine(dev, *labels[i], x0 + pad, y + rowPad, i == g_selected ? kWhite : kGrey);
        if (values[i]) {
            DWORD color = (g_capture && i == g_selected) ? kRedText : dim ? kRedText : kWhite;
            if (kSettings[i].kind == kToggle && !g_values[i] && !dim) color = kHint;
            DrawLine(dev, *values[i], x1 - pad - values[i]->w, y + rowPad, color);
        }
        y += line;
    }
    y += pad * 0.5f;
    DrawRect(dev, x0 + 1, y, x1 - 1, y + 1, kRule);
    y += 1 + pad * 0.4f;
    if (help) {
        DrawLine(dev, *help, x0 + pad, y, kHint);
        y += help->h + px * 0.2f;
    }
    if (restart) DrawLine(dev, *restart, x0 + pad, y, pending ? kRedText : kHint);
}

// ---- input to the game while the settings are open ----

typedef HRESULT(__stdcall* GetStateFn)(IDirectInputDevice8A*, DWORD, void*);
typedef HRESULT(__stdcall* GetDataFn)(IDirectInputDevice8A*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
static GetStateFn g_origGetState[2];
static GetDataFn g_origGetData[2];

// Keyboard, mouse or something else, asked once per device.
static DWORD DeviceType(IDirectInputDevice8A* dev) {
    static struct { void* dev; DWORD type; } known[16];
    for (auto& k : known)
        if (k.dev == dev) return k.type;
    DIDEVCAPS caps = {sizeof(caps)};
    DWORD type = SUCCEEDED(dev->GetCapabilities(&caps)) ? GET_DIDEVICE_TYPE(caps.dwDevType) : 0;
    for (auto& k : known)
        if (!k.dev) {
            k.dev = dev;
            k.type = type;
            break;
        }
    return type;
}

template <int I>
static HRESULT __stdcall HookGetState(IDirectInputDevice8A* self, DWORD size, void* data) {
    HRESULT hr = g_origGetState[I](self, size, data);
    // keyboard (256 keys), mouse (DIMOUSESTATE/2); a joystick's zeros would mean a stick pushed to the side
    if (g_menuOpen && SUCCEEDED(hr) && data && (size == 256 || size == sizeof(DIMOUSESTATE) || size == sizeof(DIMOUSESTATE2)))
        memset(data, 0, size);
    return hr;
}

template <int I>
static HRESULT __stdcall HookGetData(IDirectInputDevice8A* self, DWORD size, DIDEVICEOBJECTDATA* data, DWORD* inOut, DWORD flags) {
    HRESULT hr = g_origGetData[I](self, size, data, inOut, flags);
    if (!g_menuOpen || FAILED(hr) || !data || !inOut || (flags & DIGDD_PEEK) || size < sizeof(DIDEVICEOBJECTDATA)) return hr;
    DWORD type = DeviceType(self);
    if (type == DI8DEVTYPE_MOUSE) {
        *inOut = 0;
    } else if (type == DI8DEVTYPE_KEYBOARD) {  // only releases: a key held when the panel opened is let go
        DWORD kept = 0;
        for (DWORD i = 0; i < *inOut; i++) {
            DIDEVICEOBJECTDATA* d = (DIDEVICEOBJECTDATA*)((BYTE*)data + (size_t)i * size);
            if (d->dwData & 0x80) continue;
            if (kept != i) memcpy((BYTE*)data + (size_t)kept * size, d, size);
            kept++;
        }
        *inOut = kept;
    }
    return hr;
}

// The game's keyboard: nothing held while the panel is open; toggles (Caps Lock) stay.
static BOOL WINAPI GameGetKeyboardState(PBYTE keys) {
    BOOL ok = GetKeyboardState(keys);
    if (!ok || !keys) return ok;
    for (int vk = 0; vk < 256; vk++) {
        if (g_hidden[vk] && !(keys[vk] & 0x80)) g_hidden[vk] = 0;
        if (g_menuOpen || g_hidden[vk]) keys[vk] &= 0x7F;
    }
    return ok;
}

static SHORT WINAPI GameGetAsyncKeyState(int vk) {
    SHORT state = GetAsyncKeyState(vk);
    if (vk > 0 && vk < 256 && g_hidden[vk] && !(state & 0x8000)) g_hidden[vk] = 0;
    return (g_menuOpen || (vk > 0 && vk < 256 && g_hidden[vk])) ? 0 : state;
}

// Points the exe's import of dll!name at ours.
static bool PatchImport(const char* dll, const char* name, void* ours) {
    BYTE* base = (BYTE*)GetModuleHandleA(nullptr);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; d++) {
        if (_stricmp((const char*)(base + d->Name), dll) || !d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA* slots = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (strcmp(((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, name)) continue;
            DWORD old;
            if (!VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return false;
            slots->u1.Function = (DWORD_PTR)ours;
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return true;
        }
    }
    return false;
}

// Keyboard: the exe's imports. Mouse: our own keyboard device shows where dinput8's GetDeviceState/
// GetDeviceData are (for the ANSI and wide interfaces; MinHook patches the code, so the game's devices are
// covered too).
static void InstallInputBlock() {
    int keys = PatchImport("user32.dll", "GetKeyboardState", (void*)GameGetKeyboardState) +
               PatchImport("user32.dll", "GetAsyncKeyState", (void*)GameGetAsyncKeyState);
    typedef HRESULT(WINAPI * CreateFn)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
    static const GUID kIids[2] = {{0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}},
                                  {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}}};
    static const GUID kSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
    HMODULE m = LoadLibraryA("dinput8.dll");
    CreateFn create = m ? (CreateFn)GetProcAddress(m, "DirectInput8Create") : nullptr;
    void* stateDetours[2] = {(void*)HookGetState<0>, (void*)HookGetState<1>};
    void* dataDetours[2] = {(void*)HookGetData<0>, (void*)HookGetData<1>};
    int hooked = 0;
    for (int i = 0; create && i < 2; i++) {
        IDirectInput8A* di = nullptr;
        if (FAILED(create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION, kIids[i], (void**)&di, nullptr)) || !di) continue;
        IDirectInputDevice8A* kb = nullptr;
        if (SUCCEEDED(di->CreateDevice(kSysKeyboard, &kb, nullptr)) && kb) {
            void** vt = *(void***)kb;
            // the wide interface may share the code with the ANSI one: then it is already hooked
            if (MH_CreateHook(vt[9], stateDetours[i], (void**)&g_origGetState[i]) == MH_OK && MH_EnableHook(vt[9]) == MH_OK) hooked++;
            if (MH_CreateHook(vt[10], dataDetours[i], (void**)&g_origGetData[i]) == MH_OK && MH_EnableHook(vt[10]) == MH_OK) hooked++;
            kb->Release();
        }
        di->Release();
    }
    OverrideLog("overlay: game input held back while the settings are open (keyboard %d of 2, mouse %d hooks)", keys, hooked);
    if (keys < 2 || !hooked) OverrideLog("!! overlay: some game input not held back, it reaches the game under the settings");
}

// ---- frame ----

static void Draw(IDirect3DDevice9* dev, const Item* talk, int talkCount, const Panel& panel, bool menu) {
    IDirect3DSurface9* back = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))) return;
    D3DSURFACE_DESC desc;
    back->GetDesc(&desc);
    int textPx = (int)desc.Height / kScreenPerTextPx;
    if (textPx < kMinTextPx) textPx = kMinTextPx;
    DWORD now = GetTickCount();

    // Everything we touch goes back as it was: a state block for the states, the render target by hand.
    IDirect3DStateBlock9* saved = nullptr;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved))) {
        back->Release();
        return;
    }
    dev->GetRenderTarget(0, &target);
    dev->SetRenderTarget(0, back);
    bool scene = SUCCEEDED(dev->BeginScene());
    BeginOverlay(dev);
    DrawTalkers(dev, talk, talkCount, textPx, desc.Width * kLeft, desc.Height * kTop, now);
    if (panel.count >= 0) DrawGames(dev, panel, textPx, desc.Width * (1.0f - kRight), desc.Height * kGamesTop, now);
    if (menu) DrawSettings(dev, textPx, (float)desc.Width, (float)desc.Height, now);
    if (scene) dev->EndScene();
    dev->SetRenderTarget(0, target);
    if (target) target->Release();
    saved->Apply();
    saved->Release();
    back->Release();
}

static HRESULT __stdcall HookPresent(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    MenuInput(GetTickCount());
    Item talk[kMaxTalkLines];
    int nt = 0;
    if (g_talkOn) {
        VoiceTalking who[kMaxTalkLines];
        int n = VoiceTalkingNow(who, kMaxTalkLines);
        for (int i = 0; i < n; i++) {
            wcscpy_s(talk[nt].text, who[i].name[0] ? who[i].name : L"Player");
            talk[nt++].style = kPlain;
        }
        static bool logged;
        if (n && !logged) {
            logged = true;
            OverrideLog("overlay: first talker drawn");
        }
    }
    Panel panel;
    panel.count = g_gamesOn ? SessionsOpenGames(panel.games, kBrowseMax, panel.joining, sizeof(panel.joining)) : -1;
    if (panel.count > kBrowseMax) panel.count = kBrowseMax;
    bool menu = g_menuOpen;
    if (nt || panel.count >= 0 || menu) Draw(dev, talk, nt, panel, menu);
    return g_origPresent(dev, src, dst, wnd, dirty);
}

void OverlaySetDevice(void* device) {
    if (!device || g_installed) return;
    g_voiceOn = OrcsteamIniInt("voice", 1) != 0;
    g_talkOn = g_voiceOn && OrcsteamIniInt("voice_overlay", 1) != 0;
    g_gamesOn = OrcsteamIniInt("menu_games", 1) != 0;
    char key[16];
    OrcsteamIniString("settings_key", "F10", key, sizeof(key));
    int vk = OrcsteamParseKey(key);
    if (vk > 0) {
        g_menuKey = vk;
        OrcsteamKeyName(vk, g_menuKeyName, sizeof(g_menuKeyName));
    } else {
        OverrideLog("!! overlay: unknown settings_key '%s', using F10", key);
    }
    if (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN) g_strings = &kRussian;
    IDirect3DDevice9* dev = nullptr;
    static const GUID kIidDevice9 = {0xD0223B96, 0xBF7A, 0x43FD, {0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB}};
    if (FAILED(((IUnknown*)device)->QueryInterface(kIidDevice9, (void**)&dev)) || !dev) {
        OverrideLog("!! overlay: XLiveInitializeEx gave no Direct3D 9 device, nothing drawn over the game");
        return;
    }
    void* present = (*(void***)dev)[kPresentIndex];
    dev->Release();
    MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        OverrideLog("!! overlay: MinHook init failed");
        return;
    }
    if (InterlockedExchange(&g_installed, 1)) return;
    if (MH_CreateHook(present, (void*)HookPresent, (void**)&g_origPresent) != MH_OK || MH_EnableHook(present) != MH_OK) {
        OverrideLog("!! overlay: hooking Present failed, nothing drawn over the game");
        return;
    }
    InstallInputBlock();
    OverrideLog("overlay: on (who is talking %s, open games in the menu %s, settings on %s)", g_talkOn ? "yes" : "no",
                g_gamesOn ? "yes" : "no", g_menuKeyName);
}
