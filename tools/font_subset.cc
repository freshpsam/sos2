// Host tool for tools/browser_fonts.py: a font cut down to the code points
// listed in a file, one hexadecimal number per line, with HarfBuzz's
// subsetter (built from the pinned HarfBuzz source the browser links).
//   font-subset FONT CODEPOINTS OUTPUT
#include "hb-subset.h"
#include "hb.h"
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char **argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: font-subset FONT CODEPOINTS OUTPUT\n");
        return 2;
    }
    hb_blob_t *blob = hb_blob_create_from_file_or_fail(argv[1]);
    if (!blob) {
        std::fprintf(stderr, "font-subset: cannot read %s\n", argv[1]);
        return 1;
    }
    hb_face_t *face = hb_face_create(blob, 0);
    hb_subset_input_t *input = hb_subset_input_create_or_fail();
    FILE *list = std::fopen(argv[2], "r");
    if (!input || !list) {
        std::fprintf(stderr, "font-subset: cannot read %s\n", argv[2]);
        return 1;
    }
    hb_set_t *unicodes = hb_subset_input_unicode_set(input);
    char line[64];
    bool valid = true;
    while (std::fgets(line, sizeof(line), list)) {
        if (!std::strchr(line, '\n') && !std::feof(list)) {
            valid = false;
            break;
        }
        const char *p = line;
        while (*p && std::isspace(static_cast<unsigned char>(*p))) ++p;
        if (!*p) continue;
        if (!std::isxdigit(static_cast<unsigned char>(*p))) {
            valid = false;
            break;
        }
        errno = 0;
        char *end = nullptr;
        unsigned long codepoint = std::strtoul(p, &end, 16);
        while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
        if (errno || *end || codepoint > 0x10FFFF) {
            valid = false;
            break;
        }
        hb_set_add(unicodes, static_cast<hb_codepoint_t>(codepoint));
    }
    if (std::ferror(list)) valid = false;
    std::fclose(list);
    if (!valid) {
        std::fprintf(stderr, "font-subset: %s is not a list of hexadecimal code points\n", argv[2]);
        return 1;
    }
    hb_face_t *subset = hb_subset_or_fail(face, input);
    if (!subset) {
        std::fprintf(stderr, "font-subset: HarfBuzz could not subset %s\n", argv[1]);
        return 1;
    }
    hb_blob_t *result = hb_face_reference_blob(subset);
    unsigned length = 0;
    const char *data = hb_blob_get_data(result, &length);
    FILE *output = std::fopen(argv[3], "wb");
    bool ok = output && length && std::fwrite(data, 1, length, output) == length;
    if (output && std::fclose(output)) ok = false;
    if (!ok) {
        if (output) std::remove(argv[3]);
        std::fprintf(stderr, "font-subset: cannot write %s\n", argv[3]);
        return 1;
    }
    return 0;
}
