# mimalloc allocates: nothing of libpas is used.
list(FILTER bmalloc_SOURCES EXCLUDE REGEX libpas)
list(FILTER bmalloc_C_SOURCES EXCLUDE REGEX libpas)
