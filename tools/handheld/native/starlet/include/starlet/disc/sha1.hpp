#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace starlet::disc {

class Sha1 {
public:
    void update(const void* data, std::size_t size);
    // Both end the hash; the object cannot be reused.
    std::array<std::uint8_t, 20> finish();
    std::string hex();

private:
    void block(const std::uint8_t* data);
    std::array<std::uint32_t, 5> state_{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    std::array<std::uint8_t, 64> pending_{};
    std::size_t used_ = 0;
    std::uint64_t length_ = 0;
};

// Lowercase.
std::string sha1_hex(const void* data, std::size_t size);

} // namespace starlet::disc
