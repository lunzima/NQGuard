#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cwchar>
#include <string>
#include <unordered_map>

#include "lang.h"

static constexpr DWORD kMaxLangBytes = 64 * 1024;
static std::unordered_map<std::wstring, std::wstring> g_lang;
static std::unordered_map<std::wstring, std::wstring> g_english;
static std::wstring g_active_code;

static bool ValidCode(const wchar_t *code)
{
    size_t len = 0;

    if (!code || !*code)
        return false;
    for (const wchar_t *p = code; *p; ++p) {
        if (++len > 31)
            return false;
        if (!((*p >= L'a' && *p <= L'z') || (*p >= L'A' && *p <= L'Z') ||
              (*p >= L'0' && *p <= L'9') || *p == L'-'))
            return false;
    }
    return code[0] != L'-' && code[len - 1] != L'-';
}

static std::wstring Trim(const std::wstring &s)
{
    size_t start = s.find_first_not_of(L" \t\r");
    size_t end = s.find_last_not_of(L" \t\r");

    if (start == std::wstring::npos)
        return L"";
    return s.substr(start, end - start + 1);
}

bool LangLoad(const std::wstring &root, const wchar_t *code)
{
    if (!ValidCode(code))
        return false;
    std::wstring path = root + L"assets\\lang\\" + code + L".ini";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER size;
    std::string bytes;
    DWORD got = 0;
    int wide_len;
    std::wstring text;
    std::unordered_map<std::wstring, std::wstring> loaded;

    if (file == INVALID_HANDLE_VALUE)
        return false;
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > kMaxLangBytes) {
        CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<size_t>(size.QuadPart));
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) ||
        got != static_cast<DWORD>(bytes.size())) {
        CloseHandle(file);
        return false;
    }
    CloseHandle(file);

    if (bytes.size() >= 3 && bytes[0] == '\xEF' && bytes[1] == '\xBB' && bytes[2] == '\xBF')
        bytes.erase(0, 3);
    wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                   static_cast<int>(bytes.size()), nullptr, 0);
    if (wide_len <= 0)
        return false;
    text.resize(static_cast<size_t>(wide_len));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                            static_cast<int>(bytes.size()), text.data(), wide_len) != wide_len)
        return false;

    size_t pos = 0;

    while (pos < text.size()) {
        size_t end = text.find(L'\n', pos);
        std::wstring line;
        size_t eq;

        if (end == std::wstring::npos)
            end = text.size();
        line = Trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == L'#' || line[0] == L';')
            continue;
        eq = line.find(L'=');
        if (eq == std::wstring::npos)
            continue;
        std::wstring key = Trim(line.substr(0, eq));
        std::wstring value = Trim(line.substr(eq + 1));

        if (!key.empty() && !value.empty())
            loaded[key] = value;
    }
    if (loaded.empty())
        return false;
    g_lang.swap(loaded);
    g_active_code = code;
    if (_wcsicmp(code, L"en") == 0)
        g_english = g_lang;
    return true;
}

const std::wstring &LangActiveCode()
{
    return g_active_code;
}

LangTypography LangActiveTypography()
{
    auto it = g_lang.find(L"_meta.typography");

    if (it != g_lang.end() && _wcsicmp(it->second.c_str(), L"cjk") == 0)
        return LangTypography::Cjk;
    return LangTypography::Default;
}

std::wstring LangText(const wchar_t *key)
{
    auto it = g_lang.find(key);

    if (it != g_lang.end())
        return it->second;
    it = g_english.find(key);
    if (it != g_english.end())
        return it->second;
    return key;
}
