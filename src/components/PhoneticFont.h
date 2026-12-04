#pragma once

#include "fontIds.h"

// 【音标】 — the relay's word-card section marker for the British IPA line.
inline constexpr char PHONETIC_LABEL[] = "\xE3\x80\x90\xE9\x9F\xB3\xE6\xA0\x87\xE3\x80\x91";

// One bundled IPA face serves every reader size. 14pt keeps the phonetic line
// readable at the default size and avoids four copies of the same coverage;
// callers lay the card out with the larger of the body and IPA line heights.
inline constexpr int IPA_FONT_ID = NOTOSANS_IPA_14_FONT_ID;
