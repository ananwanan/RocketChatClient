#include "Emoji.h"
#include <algorithm>

std::span<const Emoji::Alias> Emoji::Aliases()
{
    static constexpr Alias entries[] = {
#include "../../../third_party/gemoji/aliases.inc"
#include "../../../third_party/joypixels-11.0.0/aliases.inc"
    };
    static const auto sorted = [] {
        std::vector<Alias> all(std::begin(entries), std::end(entries));
        std::sort(all.begin(), all.end(), [](const Alias& a, const Alias& b) { return a.name < b.name; });
        return all;
    }();
    return sorted;
}

void Emoji::Expand(std::wstring& text)
{
    if (text.find(L':') == std::wstring::npos)
        return;
    const auto aliases = Aliases();
    std::wstring result;
    size_t from = 0, fence = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == L'\\' && !fence)
        {
            ++i;
            continue;
        }
        if (text[i] == L'\x60')
        {
            size_t n = 1;
            while (i + n < text.size() && text[i + n] == L'\x60')
                ++n;
            if (!fence || fence == n)
                fence = fence ? 0 : n;
            i += n - 1;
            continue;
        }
        if (fence || text[i] != L':')
            continue;
        if (text.compare(i, 3, L"://") == 0)
        {
            i = text.find_first_of(L" \r\n\t)>", i);
            if (i == std::wstring::npos)
                break;
            continue;
        }
        auto end = text.find(L':', i + 1);
        if (end == std::wstring::npos)
            break;
        const std::wstring_view name(text.data() + i + 1, end - i - 1);
        auto p =
            std::lower_bound(std::begin(aliases), std::end(aliases), name, [](const Alias& a, std::wstring_view key) {
                return a.name < key;
            });
        if (p == std::end(aliases) || p->name != name)
            continue;
        result.append(text, from, i - from);
        result += p->value;
        from = end + 1;
        i = end;
    }
    if (from)
    {
        result.append(text, from);
        text.swap(result);
    }
}
