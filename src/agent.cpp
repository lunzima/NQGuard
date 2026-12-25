// SPDX-License-Identifier: LGPL-3.0-or-later
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <exception>
#include <memory>
#include <new>
#include <string>

#include "lang.h"

using namespace Gdiplus;

namespace {

constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\NQGuardControl";
constexpr wchar_t kWindowClass[] = L"NQGuardOsdWindow";
constexpr wchar_t kWindowTitle[] = L"NQGuard OSD";
constexpr UINT_PTR kHotkeyId = 1;
constexpr UINT_PTR kAnimTimer = 1;
constexpr UINT kRequestDoneMessage = WM_APP + 1;
constexpr ULONGLONG kSwitchCooldownMs = 300;
constexpr ULONGLONG kFadeInMs = 130;
constexpr ULONGLONG kHoldMs = 1900;
constexpr ULONGLONG kFadeOutMs = 260;
// Covers service retry windows and three PPT readbacks.
constexpr DWORD kGetTimeoutMs = 5000;
constexpr DWORD kNextTimeoutMs = 7000;
constexpr wchar_t kDefaultHotkey[] = L"Alt+Shift+Q";

// Base layout is authored for a 2560x1440 primary display and scaled uniformly.
constexpr float kBaseWidth = 568.0f;
constexpr float kBaseHeight = 160.0f;
constexpr float kBaseRadius = 31.0f;
constexpr float kShadowPad = 26.0f;

struct ModeStatus {
    int mode = 1;
    int count = 3;
    std::wstring name = L"BALANCED";
    unsigned ppt_mw = 80000;
    unsigned gfx_max = 1940;
    bool clocks_ok = false;
    bool power_ok = false;
};

enum class ReplyKind {
    Ok,
    Cooldown,
    Offline,
    Timeout,
    BadReply
};

struct RequestJob {
    HWND hwnd = nullptr;
    bool next = false;
};

struct RequestResult {
    ReplyKind kind = ReplyKind::BadReply;
    ModeStatus status;
};

struct HotkeySpec {
    UINT modifiers = MOD_ALT | MOD_SHIFT;
    UINT virtual_key = 'Q';
    std::wstring display = kDefaultHotkey;
};

struct Osd {
    HWND hwnd = nullptr;
    HDC memdc = nullptr;
    HBITMAP dib = nullptr;
    HGDIOBJ old_bitmap = nullptr;
    void* bits = nullptr;
    int bufpix_w = 0;
    int bufpix_h = 0;
    int win_x = 0;
    int win_y = 0;
    int win_w = 0;
    int win_h = 0;
    ULONGLONG anim_start = 0;
    int last_alpha = -1;
    bool animating = false;
    bool hotkey_ok = false;
    std::wstring exe_dir;
};

Osd g_osd;
HotkeySpec g_hotkey;
ULONGLONG g_last_hotkey_tick = 0;
volatile LONG g_request_busy = 0;
HANDLE g_instance_mutex = nullptr;
ULONG_PTR g_gdiplus_token = 0;
LangTypography g_ui_typography = LangTypography::Default;
enum class NameVariant {
    Amd,
    Alt,
    Plain
};
NameVariant g_name_variant = NameVariant::Amd;

void AgentLog(const wchar_t *fmt, ...);

const wchar_t *UiFontFamily()
{
    static std::wstring family;

    if (family.empty()) {
        NONCLIENTMETRICSW metrics{};

        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
            family = metrics.lfMessageFont.lfFaceName;
        } else {
            LOGFONTW font{};
            HFONT stock = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

            if (stock && GetObjectW(stock, sizeof(font), &font))
                family = font.lfFaceName;
        }
    }
    return family.c_str();
}

std::wstring BrandLine()
{
    switch (g_name_variant) {
    case NameVariant::Alt:
        return LangText(L"brand.ALT_NAME");
    case NameVariant::Plain:
        return LangText(L"brand.plain");
    default:
        return LangText(L"brand.amd");
    }
}

std::wstring LocalizedModeName(int mode, const std::wstring &fallback)
{
    static const wchar_t *const keys[3] = {L"mode.1", L"mode.2", L"mode.3"};
    std::wstring text;

    if (mode < 1 || mode > 3)
        return fallback;
    text = LangText(keys[mode - 1]);
    return text == keys[mode - 1] ? fallback : text;
}

std::wstring TrimText(const std::wstring &text)
{
    size_t first = 0;
    size_t last = text.size();

    while (first < last && std::iswspace(text[first]))
        ++first;
    while (last > first && std::iswspace(text[last - 1]))
        --last;
    return text.substr(first, last - first);
}

bool ParseHotkeyKey(const std::wstring &token, UINT *vk, std::wstring *name)
{
    static const struct {
        const wchar_t *token;
        UINT vk;
        const wchar_t *display;
    } named[] = {
        {L"Space", VK_SPACE, L"Space"},
        {L"Tab", VK_TAB, L"Tab"},
        {L"Enter", VK_RETURN, L"Enter"},
        {L"Return", VK_RETURN, L"Enter"},
        {L"Backspace", VK_BACK, L"Backspace"},
        {L"Esc", VK_ESCAPE, L"Esc"},
        {L"Escape", VK_ESCAPE, L"Esc"},
        {L"Insert", VK_INSERT, L"Insert"},
        {L"Delete", VK_DELETE, L"Delete"},
        {L"Del", VK_DELETE, L"Delete"},
        {L"Home", VK_HOME, L"Home"},
        {L"End", VK_END, L"End"},
        {L"PageUp", VK_PRIOR, L"PageUp"},
        {L"PgUp", VK_PRIOR, L"PageUp"},
        {L"PageDown", VK_NEXT, L"PageDown"},
        {L"PgDn", VK_NEXT, L"PageDown"},
        {L"Up", VK_UP, L"Up"},
        {L"Down", VK_DOWN, L"Down"},
        {L"Left", VK_LEFT, L"Left"},
        {L"Right", VK_RIGHT, L"Right"},
        {L"Pause", VK_PAUSE, L"Pause"},
        {L"PrintScreen", VK_SNAPSHOT, L"PrintScreen"},
        {L"PrtSc", VK_SNAPSHOT, L"PrintScreen"},
    };

    if (token.size() == 1) {
        wchar_t c = token[0];

        if (c >= L'a' && c <= L'z')
            c = static_cast<wchar_t>(c - L'a' + L'A');
        if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) {
            *vk = static_cast<UINT>(c);
            name->assign(1, c);
            return true;
        }
    }
    if (token.size() >= 2 && token.size() <= 3 && (token[0] == L'F' || token[0] == L'f')) {
        int n = 0;

        for (size_t i = 1; i < token.size(); ++i) {
            if (token[i] < L'0' || token[i] > L'9')
                return false;
            n = n * 10 + static_cast<int>(token[i] - L'0');
        }
        if (n >= 1 && n <= 24 && n != 12) {
            *vk = VK_F1 + static_cast<UINT>(n - 1);
            *name = L"F";
            *name += std::to_wstring(n);
            return true;
        }
        return false;
    }
    for (const auto &entry : named) {
        if (_wcsicmp(token.c_str(), entry.token) == 0) {
            *vk = entry.vk;
            *name = entry.display;
            return true;
        }
    }
    return false;
}

bool ParseHotkey(const wchar_t *text, HotkeySpec *out)
{
    UINT modifiers = 0;
    UINT vk = 0;
    std::wstring key_name;
    std::wstring input(text ? text : L"");
    size_t start = 0;

    if (input.empty())
        return false;
    while (start <= input.size()) {
        size_t plus = input.find(L'+', start);
        std::wstring token = TrimText(input.substr(start, plus == std::wstring::npos ?
                                                              std::wstring::npos : plus - start));

        if (token.empty())
            return false;
        if (_wcsicmp(token.c_str(), L"Ctrl") == 0 || _wcsicmp(token.c_str(), L"Control") == 0) {
            if (modifiers & MOD_CONTROL)
                return false;
            modifiers |= MOD_CONTROL;
        } else if (_wcsicmp(token.c_str(), L"Shift") == 0) {
            if (modifiers & MOD_SHIFT)
                return false;
            modifiers |= MOD_SHIFT;
        } else if (_wcsicmp(token.c_str(), L"Alt") == 0) {
            if (modifiers & MOD_ALT)
                return false;
            modifiers |= MOD_ALT;
        } else if (_wcsicmp(token.c_str(), L"Win") == 0 || _wcsicmp(token.c_str(), L"Windows") == 0) {
            if (modifiers & MOD_WIN)
                return false;
            modifiers |= MOD_WIN;
        } else {
            if (vk != 0 || !ParseHotkeyKey(token, &vk, &key_name))
                return false;
        }
        if (plus == std::wstring::npos)
            break;
        start = plus + 1;
    }
    if (modifiers == 0 || vk == 0)
        return false;
    out->modifiers = modifiers;
    out->virtual_key = vk;
    out->display.clear();
    if (modifiers & MOD_CONTROL)
        out->display += L"Ctrl+";
    if (modifiers & MOD_ALT)
        out->display += L"Alt+";
    if (modifiers & MOD_SHIFT)
        out->display += L"Shift+";
    if (modifiers & MOD_WIN)
        out->display += L"Win+";
    out->display += key_name;
    return true;
}

bool LoadAutoLanguage(const std::wstring &root)
{
    wchar_t locale[LOCALE_NAME_MAX_LENGTH];
    wchar_t primary[LOCALE_NAME_MAX_LENGTH];
    const wchar_t *dash;
    size_t len;

    if (LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT),
                         locale, LOCALE_NAME_MAX_LENGTH, 0) <= 0)
        return false;
    if (LangLoad(root, locale))
        return true;
    dash = wcschr(locale, L'-');
    len = dash ? static_cast<size_t>(dash - locale) : wcslen(locale);
    if (len == 0 || len >= LOCALE_NAME_MAX_LENGTH)
        return false;
    wmemcpy(primary, locale, len);
    primary[len] = L'\0';
    if (LangLoad(root, primary))
        return true;
    return _wcsicmp(primary, L"zh") == 0 && LangLoad(root, L"zh-CN");
}

bool LoadLanguagePreference(const wchar_t *requested)
{
    std::wstring root = g_osd.exe_dir;
    bool have_english = LangLoad(root, L"en");

    if (!have_english)
        AgentLog(L"lang: failed to load English resources");
    if (_wcsicmp(requested, L"auto") != 0) {
        if (LangLoad(root, requested))
            return true;
        AgentLog(L"config: invalid [ui] language=%ls; using auto", requested);
    }
    if (LoadAutoLanguage(root))
        return true;
    return have_english;
}

void InitUiPrefs()
{
    wchar_t lang[32] = L"auto";
    wchar_t name_style[32] = L"amd";
    wchar_t hotkey[128] = L"";
    const wchar_t *ini = L"C:\\ProgramData\\NQGuard\\NQGuard.ini";
    DWORD n;

    n = GetEnvironmentVariableW(L"NQGUARD_LANG", lang, 32);
    if (n == 0 || n >= 32)
        GetPrivateProfileStringW(L"ui", L"language", L"auto", lang, 32, ini);
    n = GetEnvironmentVariableW(L"NQGUARD_NAME", name_style, 32);
    if (n == 0 || n >= 32)
        GetPrivateProfileStringW(L"ui", L"name", L"amd", name_style, 32, ini);
    {
        HotkeySpec parsed;
        BOOL too_long = FALSE;

        n = GetEnvironmentVariableW(L"NQGUARD_HOTKEY", hotkey, 128);
        if (n == 0) {
            DWORD copied = GetPrivateProfileStringW(L"ui", L"hotkey", kDefaultHotkey,
                                                    hotkey, 128, ini);

            too_long = copied >= 127;
            hotkey[127] = L'\0';
        } else if (n >= 128) {
            too_long = TRUE;
            hotkey[0] = L'\0';
        }
        if (!too_long && ParseHotkey(hotkey, &parsed)) {
            g_hotkey = parsed;
        } else {
            g_hotkey = HotkeySpec();
            if (too_long)
                AgentLog(L"config: hotkey too long; using %ls", g_hotkey.display.c_str());
            else
                AgentLog(L"config: invalid hotkey=%ls; using %ls", hotkey,
                         g_hotkey.display.c_str());
        }
    }

    LoadLanguagePreference(lang);
    g_ui_typography = LangActiveTypography();
    AgentLog(L"lang: active=%ls typography=%ls",
             LangActiveCode().empty() ? L"none" : LangActiveCode().c_str(),
             g_ui_typography == LangTypography::Cjk ? L"cjk" : L"default");

    if (!_wcsicmp(name_style, L"amd"))
        g_name_variant = NameVariant::Amd;
    else if (!_wcsicmp(name_style, L"alt"))
        g_name_variant = NameVariant::Alt;
    else if (!_wcsicmp(name_style, L"plain"))
        g_name_variant = NameVariant::Plain;
    else {
        AgentLog(L"config: invalid [ui] name=%ls; using amd", name_style);
        g_name_variant = NameVariant::Amd;
    }
}

std::wstring WidenAscii(const char *s)
{
    std::wstring out;

    while (s && *s)
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*s++)));
    return out;
}

void AgentLog(const wchar_t *fmt, ...)
{
    wchar_t dir[MAX_PATH];
    wchar_t path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);

    if (n == 0 || n >= MAX_PATH - 32)
        return;
    wcscat_s(dir, MAX_PATH, L"\\NQGuard");
    CreateDirectoryW(dir, nullptr);
    wcscat_s(dir, MAX_PATH, L"\\agent.log");
    wcscpy_s(path, MAX_PATH, dir);
    FILE *f = _wfopen(path, L"a, ccs=UTF-8");

    if (!f)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fwprintf(f, L"%04u-%02u-%02u %02u:%02u:%02u.%03u ", t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fputwc(L'\n', f);
    fclose(f);
}

void TrimReply(char *s)
{
    size_t n = strlen(s);

    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

bool ParseStatus(const char *reply, ModeStatus &st)
{
    int mode = 0, count = 0, ppt_read = 0;
    unsigned ppt = 0, gfx_max = 0;
    char name[32] = "";
    char gfx_min[24] = "";
    char clocks[16] = "";
    char power[16] = "";

    if (sscanf_s(reply,
                 "OK mode=%d count=%d name=%31s ppt_mw=%u gfx_min=%23s gfx_max=%u "
                 "ppt_read_mw=%d clocks=%15s power=%15s",
                 &mode, &count, name, 31, &ppt, gfx_min, 23, &gfx_max,
                 &ppt_read, clocks, 15, power, 15) != 9)
        return false;
    if (mode < 1 || count < 1 || count > 3 || mode > count)
        return false;
    st.mode = mode;
    st.count = count;
    st.name = WidenAscii(name);
    st.ppt_mw = ppt;
    st.gfx_max = gfx_max;
    st.clocks_ok = !strcmp(clocks, "ok");
    st.power_ok = !strcmp(power, "ok");
    return true;
}

ReplyKind PipeRequest(const char *command, char *reply, size_t replysz, DWORD timeout_ms)
{
    HANDLE h;
    DWORD mode = PIPE_READMODE_MESSAGE;
    DWORD written = 0, read = 0;
    ULONGLONG deadline = GetTickCount64() + timeout_ms;

    reply[0] = '\0';
    for (;;) {
        h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                        OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE)
            break;
        if (GetLastError() != ERROR_PIPE_BUSY)
            return ReplyKind::Offline;
        if (GetTickCount64() >= deadline)
            return ReplyKind::Timeout;
        WaitNamedPipeW(kPipeName, 100);
    }
    if (!SetNamedPipeHandleState(h, &mode, nullptr, nullptr) ||
        !WriteFile(h, command, static_cast<DWORD>(strlen(command)), &written, nullptr) ||
        written != strlen(command)) {
        CloseHandle(h);
        return ReplyKind::Offline;
    }
    for (;;) {
        DWORD avail = 0;

        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
            CloseHandle(h);
            return ReplyKind::Offline;
        }
        if (avail > 0) {
            if (!ReadFile(h, reply, static_cast<DWORD>(replysz - 1), &read, nullptr)) {
                CloseHandle(h);
                return ReplyKind::Offline;
            }
            break;
        }
        if (GetTickCount64() >= deadline) {
            CloseHandle(h);
            return ReplyKind::Timeout;
        }
        Sleep(10);
    }
    CloseHandle(h);
    reply[read] = '\0';
    TrimReply(reply);
    if (!strncmp(reply, "ERR cooldown", 12))
        return ReplyKind::Cooldown;
    return ReplyKind::Ok;
}

ReplyKind QueryStatus(ModeStatus &st)
{
    char reply[512];
    ReplyKind k = PipeRequest("GET", reply, sizeof(reply), kGetTimeoutMs);

    if (k != ReplyKind::Ok)
        return k;
    if (!ParseStatus(reply, st))
        return ReplyKind::BadReply;
    return ReplyKind::Ok;
}

ReplyKind SwitchNext(ModeStatus &st)
{
    char reply[512];
    ReplyKind k = PipeRequest("NEXT", reply, sizeof(reply), kNextTimeoutMs);

    if (k != ReplyKind::Ok)
        return k;
    if (!ParseStatus(reply, st))
        return ReplyKind::BadReply;
    return ReplyKind::Ok;
}

Color AccentForMode(int mode)
{
    switch (mode) {
    case 1:
        return Color(255, 38, 166, 154);
    case 2:
        return Color(255, 59, 130, 246);
    default:
        return Color(255, 249, 115, 22);
    }
}

void RoundedRect(GraphicsPath &path, const RectF &r, float radius)
{
    float d = radius * 2.0f;

    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

std::unique_ptr<Bitmap> LoadIcon(const wchar_t *file)
{
    std::wstring path = g_osd.exe_dir + L"assets\\icons\\" + file;
    auto image = std::make_unique<Bitmap>(path.c_str());

    if (image->GetLastStatus() != Ok)
        return nullptr;
    return image;
}

enum class TextAnchor { InkTop, InkBottom };

RectF DrawTextInk(Graphics &g, const wchar_t *text, float x, float anchor_y, float px, int style,
                  TextAnchor anchor, const Color &color)
{
    FontFamily family(UiFontFamily());
    GraphicsPath outline;
    StringFormat fmt;
    RectF b;

    fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    fmt.SetTrimming(StringTrimmingNone);
    if (outline.AddString(text, -1, &family, style, px, PointF(0.0f, 0.0f), &fmt) != Ok)
        return RectF();
    outline.GetBounds(&b);
    float dx = x - b.X;
    float dy = (anchor == TextAnchor::InkTop ? anchor_y : anchor_y - (b.Y + b.Height)) - b.Y;
    Matrix move;

    move.Translate(dx, dy);
    outline.Transform(&move);
    SolidBrush brush(color);
    g.FillPath(&brush, &outline);
    return RectF(b.X + dx, b.Y + dy, b.Width, b.Height);
}

void DrawModeBars(Graphics &g, int mode, int count, const Color &accent, float right, float y)
{
    const float active_w = 28.0f, idle_w = 9.0f, gap = 6.0f, h = 4.0f;
    float total = active_w + gap * (count - 1) + idle_w * (count - 1);
    float x = right - total;

    for (int i = 0; i < count; ++i) {
        float w = (i + 1 == mode) ? active_w : idle_w;
        RectF r(x, y, w, h);
        GraphicsPath p;

        RoundedRect(p, r, h / 2.0f);
        SolidBrush b(i + 1 == mode ? accent : Color(95, 63, 78, 98));
        g.FillPath(&b, &p);
        x += w + gap;
    }
}

void DrawBadge(Graphics &g, const wchar_t *icon_file, const Color &accent, float cx, float cy,
               float r)
{
    RectF circle(cx - r, cy - r, r * 2.0f, r * 2.0f);
    LinearGradientBrush fill(Point(cx, cy - r), Point(cx, cy + r),
                             Color(255, 47, 56, 71), Color(255, 22, 29, 40));
    g.FillEllipse(&fill, circle);
    Pen ring(Color(220, accent.GetR(), accent.GetG(), accent.GetB()), 2.2f);
    g.DrawEllipse(&ring, circle);
    Pen inner(Color(48, 255, 255, 255), 1.0f);
    RectF inner_r(cx - r + 4.5f, cy - r + 4.5f, (r - 4.5f) * 2.0f, (r - 4.5f) * 2.0f);

    g.DrawEllipse(&inner, inner_r);
    if (std::unique_ptr<Bitmap> icon = LoadIcon(icon_file)) {
        float sz = r * 1.15f;
        RectF dst(cx - sz / 2.0f, cy - sz / 2.0f, sz, sz);

        g.DrawImage(icon.get(), dst, 0.0f, 0.0f, static_cast<REAL>(icon->GetWidth()),
                    static_cast<REAL>(icon->GetHeight()), UnitPixel);
    }
}

void ClearSurface()
{
    if (g_osd.bits && g_osd.bufpix_w > 0 && g_osd.bufpix_h > 0) {
        memset(g_osd.bits, 0, static_cast<size_t>(g_osd.bufpix_w) * g_osd.bufpix_h * 4);
    }
}

bool EnsureSurface(int w, int h)
{
    if (g_osd.memdc && g_osd.bufpix_w == w && g_osd.bufpix_h == h)
        return true;
    if (g_osd.memdc) {
        if (g_osd.old_bitmap)
            SelectObject(g_osd.memdc, g_osd.old_bitmap);
        DeleteDC(g_osd.memdc);
        g_osd.memdc = nullptr;
    }
    if (g_osd.dib) {
        DeleteObject(g_osd.dib);
        g_osd.dib = nullptr;
        g_osd.old_bitmap = nullptr;
        g_osd.bits = nullptr;
    }
    g_osd.memdc = CreateCompatibleDC(nullptr);
    if (!g_osd.memdc)
        return false;
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    g_osd.dib = CreateDIBSection(g_osd.memdc, &bmi, DIB_RGB_COLORS, &g_osd.bits, nullptr, 0);
    if (!g_osd.dib || !g_osd.bits)
        return false;
    g_osd.old_bitmap = SelectObject(g_osd.memdc, g_osd.dib);
    g_osd.bufpix_w = w;
    g_osd.bufpix_h = h;
    ClearSurface();
    return true;
}

void DrawSoftShadow()
{
    unsigned char *bits = static_cast<unsigned char *>(g_osd.bits);
    int w = g_osd.bufpix_w;
    int h = g_osd.bufpix_h;

    if (!bits || w <= 0 || h <= 0)
        return;

    const float s = static_cast<float>(w) / (kBaseWidth + 2.0f * kShadowPad);
    const float hw = kBaseWidth * 0.5f * s;
    const float hh = kBaseHeight * 0.5f * s;
    const float radius = kBaseRadius * s;
    const float card_cx = (kShadowPad + kBaseWidth * 0.5f) * s;
    const float card_cy = (kShadowPad + kBaseHeight * 0.5f) * s;
    const float shadow_cx = card_cx + 1.4f * s;
    const float shadow_cy = card_cy + 4.5f * s;
    const float sigma = 9.0f * s;
    const float inv_sigma = 1.0f / (sigma * 1.41421356f);
    const float peak_alpha = 58.0f;
    const float card_margin = 0.35f * s;

    for (int y = 0; y < h; ++y) {
        const float py = static_cast<float>(y) + 0.5f;

        for (int x = 0; x < w; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            float qx = std::fabs(px - card_cx) - (hw - radius);
            float qy = std::fabs(py - card_cy) - (hh - radius);
            float ox = std::max(qx, 0.0f);
            float oy = std::max(qy, 0.0f);
            float card_distance = std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - radius;

            if (card_distance <= card_margin)
                continue;

            qx = std::fabs(px - shadow_cx) - (hw - radius);
            qy = std::fabs(py - shadow_cy) - (hh - radius);
            ox = std::max(qx, 0.0f);
            oy = std::max(qy, 0.0f);
            float shadow_distance = std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - radius;
            float coverage = 0.5f * std::erfc(shadow_distance * inv_sigma);
            int alpha = static_cast<int>(peak_alpha * coverage + 0.5f);

            if (alpha <= 0)
                continue;
            if (alpha > 255)
                alpha = 255;

            const unsigned char a = static_cast<unsigned char>(alpha);
            unsigned char *p = bits + (static_cast<size_t>(y) * w + x) * 4;

            // 32-bit DIB stores channels as BGRA.
            p[0] = static_cast<unsigned char>((30 * alpha + 127) / 255);
            p[1] = static_cast<unsigned char>((19 * alpha + 127) / 255);
            p[2] = static_cast<unsigned char>((12 * alpha + 127) / 255);
            p[3] = a;
        }
    }
}

void RenderBase(Graphics &g, bool offline, const wchar_t *title, const wchar_t *detail,
                const ModeStatus &st)
{
    const float M = kShadowPad;
    const RectF card(M, M, kBaseWidth, kBaseHeight);
    Color accent = offline ? Color(255, 239, 68, 68) : AccentForMode(st.mode);

    GraphicsPath cp;
    RoundedRect(cp, card, kBaseRadius);

    LinearGradientBrush bg(PointF(card.X, card.Y), PointF(card.X, card.Y + card.Height),
                           Color(178, 244, 247, 250), Color(156, 216, 223, 232));
    g.FillPath(&bg, &cp);
    Pen border(Color(200, 255, 255, 255), 1.4f);

    g.DrawPath(&border, &cp);

    DrawBadge(g, offline ? L"guard.png" :
                           (st.mode == 1 ? L"quiet.png" : st.mode == 2 ? L"balanced.png" : L"performance.png"),
              accent, M + 84.0f, M + 80.0f, 49.0f);

    const Color ink(255, 27, 36, 48);
    const Color label(235, 64, 79, 98);

    const float brand_px = g_ui_typography == LangTypography::Cjk ? 13.0f : 12.0f;
    DrawTextInk(g, BrandLine().c_str(), M + 158.0f, M + 24.0f, brand_px,
                FontStyleBold, TextAnchor::InkTop, Color(225, 64, 80, 100));

    if (offline) {
        DrawTextInk(g, title, M + 158.0f, M + 43.0f, 30.0f, FontStyleBold, TextAnchor::InkTop, ink);
        if (detail)
            DrawTextInk(g, detail, M + 158.0f, M + 99.0f, 17.5f, FontStyleRegular,
                        TextAnchor::InkTop, Color(225, 66, 80, 97));
        std::wstring offline_status = LangText(L"status.none");
        RectF sb = DrawTextInk(g, offline_status.c_str(), M + 474.0f, M + 137.0f, 18.0f,
                               FontStyleBold, TextAnchor::InkBottom, Color(255, 185, 28, 28));
        SolidBrush dotb(accent);
        float dot_cy = sb.Y + sb.Height * 0.5f;

        g.FillEllipse(&dotb, M + 458.0f, dot_cy - 4.0f, 8.0f, 8.0f);
        return;
    }

    std::wstring mode_label = LocalizedModeName(st.mode, st.name);
    float mode_px = 33.0f;
    while (mode_px > 20.0f) {
        FontFamily probe_family(UiFontFamily());
        GraphicsPath probe;
        StringFormat probe_fmt;
        RectF probe_bounds;
        probe_fmt.SetFormatFlags(StringFormatFlagsNoWrap);
        if (probe.AddString(mode_label.c_str(), -1, &probe_family, FontStyleBold, mode_px,
                            PointF(0.0f, 0.0f), &probe_fmt) == Ok &&
            probe.GetBounds(&probe_bounds) && probe_bounds.Width <= 305.0f)
            break;
        mode_px -= 1.0f;
    }
    DrawTextInk(g, mode_label.c_str(), M + 158.0f, M + 42.0f, mode_px,
                FontStyleBold, TextAnchor::InkTop, ink);
    DrawModeBars(g, st.mode, st.count, accent, M + 545.0f, M + 27.0f);

    Pen sep(Color(55, 55, 72, 94), 1.0f);
    g.DrawLine(&sep, M + 278.0f, M + 96.0f, M + 278.0f, M + 134.0f);
    g.DrawLine(&sep, M + 432.0f, M + 96.0f, M + 432.0f, M + 134.0f);

    wchar_t ppt[48];
    wchar_t gfx[48];
    std::wstring ppt_label = LangText(L"label.ppt");
    std::wstring gfx_label = LangText(L"label.gfx_max");
    std::wstring status_label = LangText(L"label.status");

    swprintf(ppt, 48, L"%u W", st.ppt_mw / 1000u);
    swprintf(gfx, 48, L"%u MHz", st.gfx_max);
    DrawTextInk(g, ppt_label.c_str(), M + 158.0f, M + 95.0f, 12.0f,
                FontStyleBold, TextAnchor::InkTop, label);
    DrawTextInk(g, ppt, M + 158.0f, M + 140.0f, 23.0f, FontStyleBold, TextAnchor::InkBottom,
                ink);
    DrawTextInk(g, gfx_label.c_str(), M + 294.0f, M + 95.0f, 12.0f,
                FontStyleBold, TextAnchor::InkTop, label);
    DrawTextInk(g, gfx, M + 294.0f, M + 140.0f, 23.0f, FontStyleBold, TextAnchor::InkBottom,
                ink);
    DrawTextInk(g, status_label.c_str(), M + 447.0f, M + 95.0f, 12.0f,
                FontStyleBold, TextAnchor::InkTop, label);
    bool live = st.clocks_ok && st.power_ok;
    std::wstring status_text = LangText(live ? L"status.active" : L"status.check");
    float status_bottom = M + (g_ui_typography == LangTypography::Cjk ? 137.0f : 138.0f);
    RectF sb = DrawTextInk(g, status_text.c_str(), M + 460.0f, status_bottom, 18.0f, FontStyleBold,
                           TextAnchor::InkBottom,
                           live ? Color(255, 21, 128, 61) : Color(255, 180, 70, 10));
    SolidBrush status_dot(live ? Color(255, 22, 163, 74) : Color(255, 234, 88, 12));
    float dot_cy = sb.Y + sb.Height * 0.5f;

    g.FillEllipse(&status_dot, M + 446.0f, dot_cy - 4.0f, 8.0f, 8.0f);
}

bool RenderCanvas(bool offline, const wchar_t *title, const wchar_t *detail, const ModeStatus &st)
{
    MONITORINFO mi;
    POINT cursor{0, 0};
    HMONITOR mon;
    RECT work;

    GetCursorPos(&cursor);
    mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi))
        return false;
    work = mi.rcWork;
    int work_w = work.right - work.left;
    int work_h = work.bottom - work.top;
    if (work_w <= 0 || work_h <= 0)
        return false;
    float scale = std::min(static_cast<float>(work_w) / 2560.0f,
                           static_cast<float>(work_h) / 1440.0f);
    scale = std::max(0.25f, std::min(2.0f, scale));
    g_osd.win_w = static_cast<int>(std::lround((kBaseWidth + 2.0f * kShadowPad) * scale));
    g_osd.win_h = static_cast<int>(std::lround((kBaseHeight + 2.0f * kShadowPad) * scale));
    g_osd.win_x = work.left + (work_w - g_osd.win_w) / 2;
    if (g_osd.win_x + g_osd.win_w > work.right)
        g_osd.win_x = work.right - g_osd.win_w;
    if (g_osd.win_x < work.left)
        g_osd.win_x = work.left;
    int desired_top = work.top + static_cast<int>(std::lround(work_h * 0.705f));
    g_osd.win_y = desired_top - static_cast<int>(std::lround(kShadowPad * scale));
    if (g_osd.win_y + g_osd.win_h > work.bottom)
        g_osd.win_y = work.bottom - g_osd.win_h;
    if (g_osd.win_y < work.top)
        g_osd.win_y = work.top;
    if (!EnsureSurface(g_osd.win_w, g_osd.win_h))
        return false;
    ClearSurface();
    DrawSoftShadow();
    {
        Bitmap bmp(g_osd.bufpix_w, g_osd.bufpix_h, g_osd.bufpix_w * 4, PixelFormat32bppPARGB,
                   static_cast<BYTE *>(g_osd.bits));
        Graphics g(&bmp);

        g.SetCompositingMode(CompositingModeSourceOver);
        g.SetCompositingQuality(CompositingQualityHighQuality);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        g.SetPageUnit(UnitPixel);
        g.ScaleTransform(scale, scale);
        RenderBase(g, offline, title, detail, st);
        g.Flush(FlushIntentionSync);
    }
    return true;
}

void Present(unsigned char alpha)
{
    if (!g_osd.hwnd || !g_osd.memdc)
        return;
    if (g_osd.last_alpha == static_cast<int>(alpha))
        return;
    POINT dst{g_osd.win_x, g_osd.win_y};
    POINT src{0, 0};
    SIZE size{g_osd.win_w, g_osd.win_h};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};

    if (!UpdateLayeredWindow(g_osd.hwnd, nullptr, &dst, &size, g_osd.memdc, &src, 0, &blend,
                             ULW_ALPHA)) {
        AgentLog(L"osd: UpdateLayeredWindow failed error=%lu alpha=%u", GetLastError(), alpha);
        return;
    }
    g_osd.last_alpha = static_cast<int>(alpha);
}

void StartAnimation()
{
    g_osd.anim_start = GetTickCount64();
    g_osd.last_alpha = -1;
    g_osd.animating = true;
    ShowWindow(g_osd.hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(g_osd.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    Present(24);
    SetTimer(g_osd.hwnd, kAnimTimer, 16, nullptr);
}

void ShowStatus(const ModeStatus &st)
{
    if (!RenderCanvas(false, nullptr, nullptr, st))
        return;
    AgentLog(L"osd: show mode=%d/%d name=%ls ppt=%uW gfx_max=%uMHz", st.mode, st.count,
             st.name.c_str(), st.ppt_mw / 1000u, st.gfx_max);
    StartAnimation();
}

void ShowOffline(const wchar_t *title, const wchar_t *detail)
{
    ModeStatus st;

    if (!RenderCanvas(true, title, detail, st))
        return;
    AgentLog(L"osd: show offline title=%ls", title);
    StartAnimation();
}

void ShowOfflineText(const wchar_t *title_key, const wchar_t *detail_key)
{
    std::wstring title = LangText(title_key);
    std::wstring detail = LangText(detail_key);

    ShowOffline(title.c_str(), detail.c_str());
}

void OnAnimationTick()
{
    if (!g_osd.animating)
        return;
    ULONGLONG elapsed = GetTickCount64() - g_osd.anim_start;
    const ULONGLONG fade_in = kFadeInMs;
    const ULONGLONG solid_until = fade_in + kHoldMs;
    const ULONGLONG total = solid_until + kFadeOutMs;

    if (elapsed >= total) {
        KillTimer(g_osd.hwnd, kAnimTimer);
        g_osd.animating = false;
        ShowWindow(g_osd.hwnd, SW_HIDE);
        return;
    }
    unsigned a;

    if (elapsed < fade_in)
        a = static_cast<unsigned>(255 * elapsed / fade_in);
    else if (elapsed < solid_until)
        a = 255;
    else
        a = static_cast<unsigned>(255 * (total - elapsed) / kFadeOutMs);
    Present(static_cast<unsigned char>(std::max(0u, std::min(255u, a))));
}

void ShowRequestResult(const RequestResult &result)
{
    if (result.kind == ReplyKind::Ok)
        ShowStatus(result.status);
    else if (result.kind == ReplyKind::Offline)
        ShowOfflineText(L"offline.title", L"offline.detail");
    else if (result.kind == ReplyKind::Timeout)
        ShowOfflineText(L"busy.title", L"busy.detail");
    else if (result.kind == ReplyKind::BadReply)
        ShowOfflineText(L"error.title", L"error.detail");
}

DWORD WINAPI RequestWorker(void *param)
{
    RequestJob *job = static_cast<RequestJob *>(param);
    RequestResult *result = nullptr;

    try {
        result = new RequestResult;
        result->kind = job->next ? SwitchNext(result->status) : QueryStatus(result->status);
        AgentLog(L"request: %ls result=%d", job->next ? L"NEXT" : L"GET",
                 static_cast<int>(result->kind));
    } catch (...) {
        AgentLog(L"request: worker exception");
        if (result)
            result->kind = ReplyKind::BadReply;
        else
            InterlockedExchange(&g_request_busy, 0);
    }
    if (result && !PostMessageW(job->hwnd, kRequestDoneMessage, 0,
                                reinterpret_cast<LPARAM>(result))) {
        delete result;
        InterlockedExchange(&g_request_busy, 0);
    }
    delete job;
    return 0;
}

bool StartRequest(bool next)
{
    if (InterlockedCompareExchange(&g_request_busy, 1, 0) != 0) {
        AgentLog(L"request: ignored while previous request is pending");
        return false;
    }
    RequestJob *job = new (std::nothrow) RequestJob{g_osd.hwnd, next};
    HANDLE thread;

    if (!job) {
        InterlockedExchange(&g_request_busy, 0);
        AgentLog(L"request: out of memory");
        return false;
    }
    thread = CreateThread(nullptr, 0, RequestWorker, job, 0, nullptr);
    if (!thread) {
        delete job;
        InterlockedExchange(&g_request_busy, 0);
        AgentLog(L"request: CreateThread failed error=%lu", GetLastError());
        return false;
    }
    CloseHandle(thread);
    return true;
}

bool RequestAndShow()
{
    if (StartRequest(false))
        return true;
    ShowOfflineText(L"error.title", L"error.detail");
    return false;
}

void HandleHotkey()
{
    ULONGLONG now = GetTickCount64();

    if (g_last_hotkey_tick != 0 && now - g_last_hotkey_tick < kSwitchCooldownMs) {
        AgentLog(L"hotkey: ignored cooldown elapsed=%llu ms",
                 static_cast<unsigned long long>(now - g_last_hotkey_tick));
        return;
    }
    if (!StartRequest(true))
        return;
    g_last_hotkey_tick = GetTickCount64();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    try {
    switch (msg) {
    case WM_HOTKEY:
        if (wp == kHotkeyId)
            HandleHotkey();
        return 0;
    case kRequestDoneMessage: {
        std::unique_ptr<RequestResult> result(reinterpret_cast<RequestResult *>(lp));

        InterlockedExchange(&g_request_busy, 0);
        if (result)
            ShowRequestResult(*result);
        return 0;
    }
    case WM_TIMER:
        if (wp == kAnimTimer)
            OnAnimationTick();
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        if (g_osd.animating) {
            KillTimer(hwnd, kAnimTimer);
            g_osd.animating = false;
        }
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        if (g_osd.hotkey_ok)
            UnregisterHotKey(hwnd, kHotkeyId);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    } catch (const std::exception &e) {
        AgentLog(L"window: exception in message %u: %hs", msg, e.what());
    } catch (...) {
        AgentLog(L"window: unknown exception in message %u", msg);
    }
    return 0;
}

std::wstring ModuleDirectory()
{
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);

    buf[n < 32768 ? n : 32767] = L'\0';
    std::wstring path(buf);
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        path.erase(slash + 1);
    return path;
}

bool GetPngEncoder(CLSID &clsid)
{
    UINT num = 0, size = 0;
    if (GetImageEncodersSize(&num, &size) != Ok || size == 0)
        return false;
    std::unique_ptr<BYTE[]> raw(new BYTE[size]);
    auto *enc = reinterpret_cast<ImageCodecInfo *>(raw.get());
    if (GetImageEncoders(num, size, enc) != Ok)
        return false;
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(enc[i].MimeType, L"image/png") == 0) {
            clsid = enc[i].Clsid;
            return true;
        }
    }
    return false;
}

bool ParsePreviewMode(const wchar_t *text, int *mode)
{
    if (!text || text[0] < L'0' || text[0] > L'3' || text[1] != L'\0')
        return false;
    *mode = text[0] - L'0';
    return true;
}

int RenderPreview(const wchar_t *out_path, int mode)
{
    ModeStatus st;
    CLSID png;

    if (mode < 0 || mode > 3)
        mode = 2;
    st.mode = mode == 0 ? 2 : mode;
    st.count = 3;
    st.name = st.mode == 1 ? L"QUIET" : (st.mode == 2 ? L"BALANCED" : L"PERFORMANCE");
    st.ppt_mw = st.mode == 1 ? 70000u : (st.mode == 2 ? 80000u : 100000u);
    st.gfx_max = st.mode == 1 ? 1720u : (st.mode == 2 ? 1940u : 2200u);
    st.clocks_ok = true;
    st.power_ok = true;
    if (!RenderCanvas(mode == 0, nullptr, nullptr, st))
        return 2;
    if (!GetPngEncoder(png))
        return 3;
    {
        Bitmap bmp(g_osd.bufpix_w, g_osd.bufpix_h, g_osd.bufpix_w * 4, PixelFormat32bppPARGB,
                   static_cast<BYTE *>(g_osd.bits));
        if (bmp.Save(out_path, &png, nullptr) != Ok)
            return 4;
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int)
{
    try {
    typedef BOOL (WINAPI *fn_SetProcessDpiAwarenessContext)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    fn_SetProcessDpiAwarenessContext set_per_monitor = user32 ?
        reinterpret_cast<fn_SetProcessDpiAwarenessContext>(reinterpret_cast<void *>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"))) : nullptr;
    if (!set_per_monitor || !set_per_monitor(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4))))
        SetProcessDPIAware();
    g_osd.exe_dir = ModuleDirectory();

    GdiplusStartupInput input;
    if (GdiplusStartup(&g_gdiplus_token, &input, nullptr) != Ok)
        return 1;
    InitUiPrefs();

    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 2 && !wcscmp(argv[1], L"--preview")) {
        int mode = 2;
        int rc;

        if (argc < 3 || (argc >= 4 && !ParsePreviewMode(argv[3], &mode))) {
            LocalFree(argv);
            GdiplusShutdown(g_gdiplus_token);
            return 2;
        }
        rc = RenderPreview(argv[2], mode);
        LocalFree(argv);
        GdiplusShutdown(g_gdiplus_token);
        return rc;
    }

    g_instance_mutex = CreateMutexW(nullptr, TRUE, L"Local\\NQGuardAgentMutex");
    if (g_instance_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        LocalFree(argv);
        if (g_gdiplus_token)
            GdiplusShutdown(g_gdiplus_token);
        return 0;
    }

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kWindowClass;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc)) {
        LocalFree(argv);
        if (g_instance_mutex)
            CloseHandle(g_instance_mutex);
        GdiplusShutdown(g_gdiplus_token);
        return 1;
    }

    g_osd.hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW |
                                     WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                                 kWindowClass, kWindowTitle, WS_POPUP, 0, 0, 1, 1,
                                 nullptr, nullptr, inst, nullptr);
    if (!g_osd.hwnd) {
        LocalFree(argv);
        if (g_instance_mutex)
            CloseHandle(g_instance_mutex);
        GdiplusShutdown(g_gdiplus_token);
        return 1;
    }
    LocalFree(argv);
    {
        BOOL registered = RegisterHotKey(g_osd.hwnd, kHotkeyId,
                                         g_hotkey.modifiers | MOD_NOREPEAT, g_hotkey.virtual_key);
        DWORD hotkey_error = registered ? 0u : GetLastError();

        g_osd.hotkey_ok = registered != 0;
        AgentLog(L"agent: started pid=%lu hotkey_ok=%d hotkey=%ls hotkey_error=%lu cooldown_ms=%llu",
                 GetCurrentProcessId(), g_osd.hotkey_ok ? 1 : 0, g_hotkey.display.c_str(),
                 hotkey_error, static_cast<unsigned long long>(kSwitchCooldownMs));
    }
    if (!g_osd.hotkey_ok)
        ShowOfflineText(L"hotkey.title", L"hotkey.detail");
    else
        RequestAndShow();

    MSG msg;

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    AgentLog(L"agent: exiting pid=%lu", GetCurrentProcessId());
    if (g_osd.memdc) {
        if (g_osd.old_bitmap)
            SelectObject(g_osd.memdc, g_osd.old_bitmap);
        DeleteDC(g_osd.memdc);
    }
    if (g_osd.dib)
        DeleteObject(g_osd.dib);
    if (g_instance_mutex)
        CloseHandle(g_instance_mutex);
    GdiplusShutdown(g_gdiplus_token);
    return 0;
    } catch (const std::exception &e) {
        AgentLog(L"agent: fatal startup/runtime exception: %hs", e.what());
    } catch (...) {
        AgentLog(L"agent: unknown fatal exception");
    }
    return 1;
}
