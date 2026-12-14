/*
 * Wine built-in input methods
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_IME_H
#define __WINE_IME_H

#include "windef.h"
#include "winuser.h"
#include "imm.h"

struct wine_ime_layout
{
    WORD id;
    DWORD conversion;
    DWORD sentence;
};

static inline const struct wine_ime_layout *wine_get_ime_layout( HKL hkl )
{
    /* Windows default input methods, with the conversion and sentence
     * capabilities reported by ImmGetProperty. The high word identifies
     * the layout; the low word can be a different user language.
     * https://learn.microsoft.com/en-us/windows-hardware/manufacture/desktop/windows-language-pack-default-values#input-method-editors */
    static const struct wine_ime_layout layouts[] =
    {
        { MAKELANGID(LANG_AMHARIC, SUBLANG_AMHARIC_ETHIOPIA) },
        { MAKELANGID(LANG_BENGALI, SUBLANG_BENGALI_INDIA) },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED),
          IME_CMODE_NATIVE | IME_CMODE_FULLSHAPE, IME_SMODE_PLAURALCLAUSE },
        { MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_TRADITIONAL) },
        { MAKELANGID(LANG_GUJARATI, SUBLANG_GUJARATI_INDIA) },
        { MAKELANGID(LANG_HINDI, SUBLANG_HINDI_INDIA) },
        { MAKELANGID(LANG_JAPANESE, SUBLANG_JAPANESE_JAPAN),
          IME_CMODE_NATIVE | IME_CMODE_FULLSHAPE | IME_CMODE_KATAKANA, IME_SMODE_PLAURALCLAUSE | IME_SMODE_CONVERSATION },
        { MAKELANGID(LANG_KANNADA, SUBLANG_KANNADA_INDIA) },
        { MAKELANGID(LANG_KOREAN, SUBLANG_KOREAN), IME_CMODE_NATIVE | IME_CMODE_FULLSHAPE, IME_SMODE_NONE },
        { MAKELANGID(LANG_MALAYALAM, SUBLANG_MALAYALAM_INDIA) },
        { MAKELANGID(LANG_MARATHI, SUBLANG_MARATHI_INDIA) },
        { MAKELANGID(LANG_NEPALI, SUBLANG_NEPALI_NEPAL) },
        { MAKELANGID(LANG_ODIA, SUBLANG_ODIA_INDIA) },
        { MAKELANGID(LANG_PUNJABI, SUBLANG_PUNJABI_INDIA) },
        { MAKELANGID(LANG_TAMIL, SUBLANG_TAMIL_INDIA) },
        { MAKELANGID(LANG_TAMIL, SUBLANG_TAMIL_SRI_LANKA) },
        { MAKELANGID(LANG_TELUGU, SUBLANG_TELUGU_INDIA) },
        { MAKELANGID(LANG_TIGRINYA, SUBLANG_TIGRINYA_ETHIOPIA) },
        { MAKELANGID(LANG_VIETNAMESE, SUBLANG_VIETNAMESE_VIETNAM) },
        { MAKELANGID(LANG_YI, SUBLANG_YI_PRC) },
    };
    static const struct wine_ime_layout explicit_ime = {0};
    unsigned int i;

    if ((HIWORD(hkl) & 0xf000) == 0xe000) return &explicit_ime;
    for (i = 0; i < ARRAY_SIZE(layouts); ++i)
        if (layouts[i].id == HIWORD(hkl)) return layouts + i;
    return NULL;
}

/* An IME with native conversion but no sentence modes composes character
 * by character. A plain keyboard has neither capability. */
static inline BOOL wine_ime_uses_char_input( DWORD conversion, DWORD sentence )
{
    return (conversion & IME_CMODE_NATIVE) && sentence == IME_SMODE_NONE;
}

#endif
