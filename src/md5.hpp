// md5.hpp - small incremental MD5 (RFC 1321), used for -R exactly like GNU sort.
#pragma once
#include <cstddef>
#include <cstdint>

namespace parsort {

struct Md5 {
    uint32_t a = 0x67452301, b = 0xefcdab89, c = 0x98badcfe, d = 0x10325476;
    uint64_t total = 0;
    unsigned char buf[64];
    size_t buflen = 0;
    void update(const void* data, size_t len);
    void finish(unsigned char out[16]);   // standard digest byte order
};

} // namespace parsort
