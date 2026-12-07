#pragma once

#include "engine/contracts/jis_kana.h"
#include "engine/japanese/romaji_converter.h"
#include "utils/common_utils.h"
#include <string_view>

namespace FanyImeIpc
{
inline std::wstring JapaneseScriptText(std::string_view raw, UINT key)
{
    std::wstring text;
    if (key == VK_F9)
    {
        for (const unsigned char ch : raw)
            if (ch != '\'' && ch != japanese::RomajiEditBoundary)
                text.push_back(ch >= '!' && ch <= '~' ? static_cast<wchar_t>(0xff01 + ch - '!') : ch);
        return text;
    }
    text = japanese::FormatKanaPreedit(raw, false, {}, false, true).text;
    if (key == VK_F6)
        return text;
    text = string_to_wstring(japanese::HiraganaToKatakana(wstring_to_string(text)));
    if (key == VK_F8 && !text.empty())
    {
        const int length = static_cast<int>(text.size());
        const int size = LCMapStringW(MAKELCID(MAKELANGID(LANG_JAPANESE, SUBLANG_DEFAULT), SORT_DEFAULT),
                                      LCMAP_HALFWIDTH, text.data(), length, nullptr, 0);
        std::wstring half(size, L'\0');
        if (size && LCMapStringW(MAKELCID(MAKELANGID(LANG_JAPANESE, SUBLANG_DEFAULT), SORT_DEFAULT), LCMAP_HALFWIDTH,
                                 text.data(), length, half.data(), size))
            return half;
    }
    return text;
}
} // namespace FanyImeIpc
