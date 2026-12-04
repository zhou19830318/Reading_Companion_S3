// Single translation unit for the vendored minimp3 decoder.
//
// minimp3 is a single-header C library: exactly one .cpp must define
// MINIMP3_IMPLEMENTATION so the tables and functions are emitted once. Every
// other consumer includes <minimp3.h> (declarations only).
//
// MINIMP3_ONLY_MP3 trims the (unused) MP1/MP2 paths: no extra flash, and the
// decoder state stays at ~9 KB for the C3/C61 targets that never call it.
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"
