#pragma once

#include <library/cpp/regex/pcre/regexp.h>

#include <util/generic/strbuf.h>
#include <util/generic/typetraits.h>
#include <util/generic/vector.h>

#include <string>

namespace NYdb::NConsoleClient {

Y_HAS_MEMBER(SrcPath);
Y_HAS_MEMBER(SrcPathDb);

inline bool IsExcluded(const char* str, const TVector<TRegExMatch>& exclusionPatterns) {
    for (const auto& pattern : exclusionPatterns) {
        if (pattern.Match(str)) {
            return true;
        }
    }

    return false;
}

inline bool IsExcluded(const std::string& str, const TVector<TRegExMatch>& exclusionPatterns, TStringBuf relativeRoot = {}) {
    if (IsExcluded(str.c_str(), exclusionPatterns)) {
        return true;
    }
    TStringBuf relative(str);
    return !relativeRoot.empty() && relative.SkipPrefix(relativeRoot) && relative.SkipPrefix("/")
        && IsExcluded(relative.data(), exclusionPatterns);
}

template <typename TItem>
bool IsItemExcluded(const TItem& item, const TVector<TRegExMatch>& exclusionPatterns, TStringBuf relativeRoot = {}) {
    if (IsExcluded(item.Src, exclusionPatterns, relativeRoot)) {
        return true;
    }

    if constexpr (THasSrcPath<TItem>::value) {
        if (!item.SrcPath.empty() && IsExcluded(item.SrcPath, exclusionPatterns, relativeRoot)) {
            return true;
        }
    }

    if constexpr (THasSrcPathDb<TItem>::value) {
        if (!item.SrcPathDb.empty() && IsExcluded(item.SrcPathDb, exclusionPatterns, relativeRoot)) {
            return true;
        }
    }

    return false;
}

template <typename TSettings>
void ExcludeItems(TSettings& settings, const TVector<TRegExMatch>& exclusionPatterns, TStringBuf relativeRoot = {}) {
    auto items(std::move(settings.Item_));
    for (auto& item : items) {
        if (IsItemExcluded(item, exclusionPatterns, relativeRoot)) {
            continue;
        }

        settings.AppendItem(std::move(item));
    }
}

}
