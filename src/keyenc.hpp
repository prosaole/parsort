// keyenc.hpp - normalized sort keys: GNU sort order as memcmp-sortable,
// NUL-free byte strings (so that a pure string sorter such as pS5 can be used).
//
// Key layout for one line:
//   for every -k key (or the global key):   frame(inner_encoding(key), key.reverse)
//   last-resort (whole line) unless keys && (-u || -s):  frame(inner(line), -r)
//   input index (10 bytes, 7 bits each, high bit set)  -> stable order
//   0x00 terminator
//
// frame(): ascending: 0x00 -> 01 02, 0x01 -> 01 03, other bytes verbatim,
//          terminator 01 01 (sorts before any continuation).
//          descending: bytes complemented (b -> 255-b), then 0x00 -> 01 02,
//          0x01 -> 01 03, 0xFF -> FF FE, terminator FF FF (sorts after any
//          continuation).  Both frames are prefix free, so concatenation keeps
//          the lexicographic order of the key tuple.
#pragma once
#include "compare.hpp"
#include <string>

namespace parsort {

// Can the current options be expressed as normalized keys at all?
// (-V and -R need the comparator mode.)
bool keyenc_supported();

// Do the keys need anything beyond the raw line (i.e. not the zero-copy path)?
bool keyenc_whole_line_bytes();

// Append the encoded key of LINE (input position INDEX) to OUT.
// Returns false if this line cannot be encoded (e.g. embedded NUL in a
// locale-collated key); the caller then falls back to the comparator mode.
bool encode_line(const Line& line, uint64_t index, std::string& out);

// Exposed for unit tests.
void frame(std::string& out, const unsigned char* p, size_t n, bool reverse);
bool encode_inner_numeric(const char* s, std::string& out);   // -n
void encode_inner_general(const char* s, std::string& out);   // -g

} // namespace parsort
