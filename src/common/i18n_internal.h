#pragma once

#include "common/i18n.h"
#include <cstddef>

namespace hoverdict::i18n_detail {

struct StrOverride {
    StrId id;
    const char* val;
};

struct ZhOverride {
    StrId id;
    const char* hans;
    const char* hant;
};

struct LocaleRow {
    StrId id;
    const char* v[9]; // Ja, Ko, Es, Fr, De, Ru, Ar, Pt, It
};

const ZhOverride* zhTableData();
size_t zhTableSize();
const StrOverride* trTableData();
size_t trTableSize();
const LocaleRow* localeTableData();
size_t localeTableSize();

} // namespace hoverdict::i18n_detail
