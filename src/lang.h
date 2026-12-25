#ifndef NQGUARD_LANG_H
#define NQGUARD_LANG_H

#include <string>

enum class LangTypography {
    Default,
    Cjk
};

bool LangLoad(const std::wstring &root, const wchar_t *code);
const std::wstring &LangActiveCode();
LangTypography LangActiveTypography();
std::wstring LangText(const wchar_t *key);

#endif
