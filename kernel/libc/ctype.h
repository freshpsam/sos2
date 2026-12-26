#ifndef SOS2_CTYPE_H
#define SOS2_CTYPE_H

/* Locale-independent ASCII rules used by hostap's wire-format helpers. */
static inline int isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

static inline int isupper(int c) { return c >= 'A' && c <= 'Z'; }

static inline int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static inline int tolower(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }
#endif
