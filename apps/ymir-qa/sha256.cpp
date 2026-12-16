#include "bundle.hpp"

#ifdef _WIN32
    #include <bcrypt.h>
    #include <windows.h>
#else
    #include <openssl/sha.h>
#endif

namespace qa {

std::array<uint8, 32> Sha256Bytes(std::span<const uint8> bytes) {
    std::array<uint8, 32> digest{};
#ifdef _WIN32
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<uint8 *>(bytes.data()),
                   static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size())) < 0) {
        throw std::runtime_error("BCryptHash failed");
    }
#else
    if (!SHA256(bytes.data(), bytes.size(), digest.data())) {
        throw std::runtime_error("SHA256 failed");
    }
#endif
    return digest;
}

std::string Sha256(std::span<const uint8> bytes) {
    auto digest = Sha256Bytes(bytes);
    return fmt::format("{:02x}", fmt::join(digest, ""));
}

} // namespace qa
