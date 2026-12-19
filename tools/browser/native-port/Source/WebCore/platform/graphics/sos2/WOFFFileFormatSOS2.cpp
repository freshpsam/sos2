#include "config.h"
#include "WOFFFileFormat.h"

#include "SharedBuffer.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H
#include <wtf/StdLibExtras.h>

namespace WebCore {

// FreeType reads WOFF and WOFF2 fonts (HAVE(WOFF_SUPPORT)), but unpacks one
// anew for every face it opens, and Skia opens a face for each variation
// instance in use: each weight, width, slant and optical size. A large
// variable font such as Material Symbols (4 MB, 10.8 MB unpacked) would be
// held once per instance. Unpacked here, the instances share one copy.
// FreeType's whole-font table (tag 0) is the font it unpacked. A collection
// stays packed, since FreeType unpacks only the face asked for.
bool convertWOFFToSfntIfNecessary(RefPtr<SharedBuffer>& buffer)
{
    if (!buffer)
        return false;
    auto data = buffer->span();
    bool isWoff = spanHasPrefix(data, "wOFF"_span);
    bool isWoff2 = spanHasPrefix(data, "wOF2"_span);
    if (data.size() < 8 || (!isWoff && !isWoff2))
        return false;

    // Both WOFF (44-byte header) and WOFF2 (48-byte header) store totalSfntSize
    // as a big-endian uint32 at offset 16. Reject truncated or oversized claims
    // (including collections) before FreeType decompresses them into memory.
    static constexpr size_t maximumSfntSize = 32 * 1024 * 1024;
    size_t headerSize = isWoff2 ? 48 : 44;
    if (data.size() < headerSize) {
        buffer = nullptr;
        return true;
    }
    uint32_t declaredSize = (static_cast<uint32_t>(data[16]) << 24)
        | (static_cast<uint32_t>(data[17]) << 16)
        | (static_cast<uint32_t>(data[18]) << 8)
        | static_cast<uint32_t>(data[19]);
    if (!declaredSize || declaredSize > maximumSfntSize) {
        buffer = nullptr;
        return true;
    }
    if (spanHasPrefix(data.subspan(4), "ttcf"_span))
        return false;

    Vector<uint8_t> sfnt;
    FT_Library library;
    if (!FT_Init_FreeType(&library)) {
        FT_Face face;
        if (!FT_New_Memory_Face(library, data.data(), data.size(), 0, &face)) {
            FT_ULong size = 0;
            if (FT_Load_Sfnt_Table(face, 0, 0, nullptr, &size) || !size || size > maximumSfntSize || !sfnt.tryGrow(size)
                || FT_Load_Sfnt_Table(face, 0, 0, sfnt.mutableSpan().data(), &size))
                sfnt.clear();
            FT_Done_Face(face);
        }
        FT_Done_FreeType(library);
    }
    if (sfnt.isEmpty())
        buffer = nullptr;
    else
        buffer = SharedBuffer::create(WTF::move(sfnt));
    return true;
}

} // namespace WebCore
