#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Pure, hardware-free logic shared by firmware and host mock build (test/, no ESP-IDF/FreeRTOS/
// NimBLE/NVS/cJSON/PSA). Single source of truth — main/crypto_warmup.hpp and main/main.cpp
// delegate here to pre-warm ESP-IDF's lazy process-lifetime crypto locks, hardware-accelerator
// ISRs, shared crypto GDMA channels, and PSA runtime at early boot so the first outbound TLS
// handshake cannot bisect the main contiguous INTERNAL free block. See test/README.md.
namespace tk {

// Strictly above ESP-IDF v6.1 SHA_DMA_MODE_THRESHOLD on all supported targets (256 B on esp32s3,
// 128 B on esp32c3/esp32c6) and a multiple of the 64 B SHA-256 block size so a DMA-capable DRAM
// input enters SHA_DMA_MODE and initializes the shared crypto GDMA channels.
inline constexpr std::size_t kCryptoWarmupShaDmaBytes = 320;
inline constexpr std::size_t kCryptoWarmupSha384Bytes = 128;
inline constexpr std::size_t kCryptoWarmupSha1Bytes = 64;
inline constexpr std::size_t kCryptoWarmupDigestMaxBytes = 48;

inline constexpr std::size_t kCryptoWarmupAesKeyBytes = 16;
inline constexpr std::size_t kCryptoWarmupAesNonceBytes = 12;
inline constexpr std::size_t kCryptoWarmupAesPlainBytes = 16;
inline constexpr std::size_t kCryptoWarmupAesTagBytes = 16;
inline constexpr std::size_t kCryptoWarmupAesCipherBytes =
    kCryptoWarmupAesPlainBytes + kCryptoWarmupAesTagBytes;

// 512-bit RSA modulus satisfies both mbedtls_rsa_check_pubkey() (>= 128 bits, odd, byte-aligned)
// and PKCS#1 v1.5 + SHA-256 DigestInfo encoding (>= 62 bytes), while keeping the DER public key
// compact (74 B) and verifying via hardware modular exponentiation (s^e mod N).
inline constexpr std::size_t kCryptoWarmupRsaModulusBytes = 64;
inline constexpr std::size_t kCryptoWarmupRsaPubkeyDerBytes = 74;
inline constexpr std::size_t kCryptoWarmupRsaHashBytes = 32;
inline constexpr std::size_t kCryptoWarmupP256PubkeyBytes = 65;

// Matches PSA_ERROR_INVALID_SIGNATURE; static_assert-verified in main/crypto_warmup.hpp.
inline constexpr std::int32_t kCryptoWarmupPsaSuccess = 0;
inline constexpr std::int32_t kCryptoWarmupPsaInvalidSignature = -149;

static_assert(kCryptoWarmupShaDmaBytes > 256 && (kCryptoWarmupShaDmaBytes % 64) == 0);
static_assert(kCryptoWarmupShaDmaBytes >= 176); // scratch layout holds RSA DER + sig + hash

// Standard FIPS 186-4 / SEC 2 NIST P-256 (secp256r1) uncompressed generator point G (0x04 || Gx || Gy).
// Importing it as an ECC public key runs mbedtls_ecp_check_pubkey() -> esp_ecc_point_verify()
// on targets with hardware ECC (esp32c6), initializing s_crypto_ecc_lock at boot.
inline constexpr std::array<std::uint8_t, kCryptoWarmupP256PubkeyBytes> kCryptoWarmupP256Pubkey = {
    0x04,
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47,
    0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0,
    0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96,
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b,
    0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce,
    0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5,
};

enum class CryptoWarmupHashAlg : std::uint8_t {
    Sha256 = 0,
    Sha384 = 1,
    Sha1   = 2,
};

enum CryptoWarmupFailure : std::uint8_t {
    kCryptoWarmupNone    = 0,
    kCryptoWarmupInit    = 1u << 0,
    kCryptoWarmupScratch = 1u << 1,
    kCryptoWarmupShaDma  = 1u << 2,
    kCryptoWarmupSha384  = 1u << 3,
    kCryptoWarmupSha1    = 1u << 4,
    kCryptoWarmupAesGcm  = 1u << 5,
    kCryptoWarmupRsaMpi  = 1u << 6,
    kCryptoWarmupEcc     = 1u << 7,
};

struct CryptoWarmupResult {
    std::uint8_t failed_mask{kCryptoWarmupNone};
    bool ok() const noexcept { return failed_mask == kCryptoWarmupNone; }
};

#if defined(__GNUC__)
#define TK_CRYPTO_WARMUP_INLINE __attribute__((always_inline)) inline
#else
#define TK_CRYPTO_WARMUP_INLINE inline
#endif

// Write RFC 8017 Appendix A.1.1 DER RSAPublicKey for N = 2^511 + 1 (64 B odd, MSB set) and e = 65537.
TK_CRYPTO_WARMUP_INLINE std::size_t fill_crypto_warmup_rsa_pubkey_der(
    std::uint8_t* out, std::size_t capacity) noexcept {
    if (!out || capacity < kCryptoWarmupRsaPubkeyDerBytes) return 0;
    std::memset(out, 0, kCryptoWarmupRsaPubkeyDerBytes);
    out[0] = 0x30; // SEQUENCE
    out[1] = 0x48; // 72 bytes (67 B modulus INTEGER + 5 B exponent INTEGER)
    out[2] = 0x02; // INTEGER (modulus N)
    out[3] = 0x41; // 65 bytes (leading 0x00 + 64 B unsigned big-endian N)
    out[4] = 0x00;
    out[5] = 0x80; // MSB set -> exact 512-bit modulus
    out[68] = 0x01; // LSB set -> odd modulus required by hardware Montgomery MPI
    out[69] = 0x02; // INTEGER (publicExponent e = 65537)
    out[70] = 0x03;
    out[71] = 0x01;
    out[72] = 0x00;
    out[73] = 0x01;
    return kCryptoWarmupRsaPubkeyDerBytes;
}

// Write a 64-byte big-endian non-trivial base (2, strictly 1 < sig < N) so RSA verification
// executes hardware modular exponentiation before rejecting the PKCS#1 v1.5 digest mismatch.
TK_CRYPTO_WARMUP_INLINE std::size_t fill_crypto_warmup_rsa_signature(
    std::uint8_t* out, std::size_t capacity) noexcept {
    if (!out || capacity < kCryptoWarmupRsaModulusBytes) return 0;
    std::memset(out, 0, kCryptoWarmupRsaModulusBytes);
    out[kCryptoWarmupRsaModulusBytes - 1] = 0x02;
    return kCryptoWarmupRsaModulusBytes;
}

// Returning PSA_ERROR_INVALID_SIGNATURE proves PSA imported the key, encoded the DigestInfo,
// executed hardware modular exponentiation (initializing MPI lock + RSA ISR), and then rejected
// the dummy signature. Earlier argument/memory/hardware errors return false.
inline constexpr bool crypto_warmup_rsa_verify_exercised(std::int32_t psa_status) noexcept {
    return psa_status == kCryptoWarmupPsaInvalidSignature ||
           psa_status == kCryptoWarmupPsaSuccess;
}

// Hardware-free warmup orchestration over an injected PSA/DMA-buffer seam.
// Guarantees: init runs before temporary scratch allocation; scratch and every imported volatile
// key are cleaned up at most once on every return or exception, with cleanup errors surfaced in
// failed_mask rather than silently dropped; each independent primitive step executes even if an
// earlier primitive failed.
template <class Ops>
CryptoWarmupResult run_crypto_warmup(Ops& ops) noexcept {
    CryptoWarmupResult result{};
    try {
        if (ops.init() != kCryptoWarmupPsaSuccess) {
            result.failed_mask |= kCryptoWarmupInit;
            return result;
        }
    } catch (...) {
        result.failed_mask |= kCryptoWarmupInit;
        return result;
    }

    struct ScopedScratch {
        Ops* ops_ptr;
        std::uint8_t* ptr{nullptr};
        explicit ScopedScratch(Ops* o) noexcept : ops_ptr(o) {}
        TK_CRYPTO_WARMUP_INLINE bool close() noexcept {
            if (!ptr) return true;
            std::uint8_t* p = ptr;
            ptr = nullptr;
            try {
                ops_ptr->free_dma(p);
                return true;
            } catch (...) {
                return false;
            }
        }
        ~ScopedScratch() noexcept { (void)close(); }
        ScopedScratch(const ScopedScratch&) = delete;
        ScopedScratch& operator=(const ScopedScratch&) = delete;
    };

    struct ScopedKey {
        Ops* ops_ptr;
        std::uint32_t id{0};
        explicit ScopedKey(Ops* o) noexcept : ops_ptr(o) {}
        TK_CRYPTO_WARMUP_INLINE bool close() noexcept {
            if (id == 0) return true;
            const std::uint32_t saved = id;
            id = 0;
            try {
                return ops_ptr->destroy_key(saved) == kCryptoWarmupPsaSuccess;
            } catch (...) {
                return false;
            }
        }
        ~ScopedKey() noexcept { (void)close(); }
        ScopedKey(const ScopedKey&) = delete;
        ScopedKey& operator=(const ScopedKey&) = delete;
    };

    ScopedScratch scratch(&ops);
    try {
        scratch.ptr = static_cast<std::uint8_t*>(ops.alloc_dma(kCryptoWarmupShaDmaBytes));
    } catch (...) {
        scratch.ptr = nullptr;
    }
    if (!scratch.ptr) {
        result.failed_mask |= kCryptoWarmupScratch;
        return result;
    }

    std::memset(scratch.ptr, 0, kCryptoWarmupShaDmaBytes);
    std::uint8_t digest[kCryptoWarmupDigestMaxBytes]{};

    // 1-3. SHA-256 over DMA-capable DRAM (> 256 B) warms s_crypto_sha_aes_lock + shared crypto
    //      GDMA (s3/c3/c6) and parallel SHA2_256 engine semaphore (esp32); SHA-384 and SHA-1 warm
    //      classic esp32's SHA2_384/512 and SHA1 parallel engine semaphores.
    struct HashStep {
        CryptoWarmupHashAlg alg;
        std::uint16_t input_bytes;
        std::uint8_t digest_bytes;
        std::uint8_t fail_bit;
    };
    static constexpr HashStep kHashSteps[] = {
        {CryptoWarmupHashAlg::Sha256, kCryptoWarmupShaDmaBytes, 32, kCryptoWarmupShaDma},
        {CryptoWarmupHashAlg::Sha384, kCryptoWarmupSha384Bytes, 48, kCryptoWarmupSha384},
        {CryptoWarmupHashAlg::Sha1,   kCryptoWarmupSha1Bytes,   20, kCryptoWarmupSha1},
    };
    for (const auto& step : kHashSteps) {
        try {
            std::size_t out_len = 0;
            if (ops.hash(step.alg, scratch.ptr, step.input_bytes, digest, step.digest_bytes,
                         &out_len) != kCryptoWarmupPsaSuccess ||
                out_len != step.digest_bytes) {
                result.failed_mask |= step.fail_bit;
            }
        } catch (...) {
            result.failed_mask |= step.fail_bit;
        }
    }

    // 4. AES-128-GCM: warms esp_aes_intr_alloc (ETS_AES_INTR_SOURCE) and crypto DMA (s3/c3/c6).
    //    scratch.ptr[0..95] is already zeroed from step 1 and untouched by const hash reads.
    {
        ScopedKey key(&ops);
        try {
            std::size_t out_len = 0;
            const auto imported =
                ops.import_aes_gcm(scratch.ptr, kCryptoWarmupAesKeyBytes, &key.id);
            if (imported != kCryptoWarmupPsaSuccess || key.id == 0 ||
                ops.aead_gcm_encrypt(key.id, scratch.ptr + 16, kCryptoWarmupAesNonceBytes,
                                     scratch.ptr + 32, kCryptoWarmupAesPlainBytes,
                                     scratch.ptr + 64, kCryptoWarmupAesCipherBytes, &out_len) !=
                    kCryptoWarmupPsaSuccess ||
                out_len != kCryptoWarmupAesCipherBytes) {
                result.failed_mask |= kCryptoWarmupAesGcm;
            }
        } catch (...) {
            result.failed_mask |= kCryptoWarmupAesGcm;
        }
        if (!key.close()) result.failed_mask |= kCryptoWarmupAesGcm;
    }

    // 5. RSA-512 PKCS#1 v1.5 verify: warms s_crypto_mpi_lock (all targets) and
    //    ETS_RSA_INTR_SOURCE (s3/c3/c6). scratch.ptr[144..175] remains zeroed from step 1.
    {
        ScopedKey key(&ops);
        try {
            const std::size_t der_len =
                fill_crypto_warmup_rsa_pubkey_der(scratch.ptr, kCryptoWarmupShaDmaBytes);
            const std::size_t sig_len =
                fill_crypto_warmup_rsa_signature(scratch.ptr + 80, kCryptoWarmupShaDmaBytes - 80);
            const auto imported = ops.import_rsa_verify(scratch.ptr, der_len, &key.id);
            if (imported != kCryptoWarmupPsaSuccess || key.id == 0 ||
                !crypto_warmup_rsa_verify_exercised(ops.rsa_verify_sha256(
                    key.id, scratch.ptr + 144, kCryptoWarmupRsaHashBytes, scratch.ptr + 80,
                    sig_len))) {
                result.failed_mask |= kCryptoWarmupRsaMpi;
            }
        } catch (...) {
            result.failed_mask |= kCryptoWarmupRsaMpi;
        }
        if (!key.close()) result.failed_mask |= kCryptoWarmupRsaMpi;
    }

    // 6. P-256 public key import: warms s_crypto_ecc_lock on hardware-ECC targets (esp32c6).
    {
        ScopedKey key(&ops);
        try {
            const auto imported = ops.import_p256_public(
                kCryptoWarmupP256Pubkey.data(), kCryptoWarmupP256Pubkey.size(), &key.id);
            if (imported != kCryptoWarmupPsaSuccess || key.id == 0) {
                result.failed_mask |= kCryptoWarmupEcc;
            }
        } catch (...) {
            result.failed_mask |= kCryptoWarmupEcc;
        }
        if (!key.close()) result.failed_mask |= kCryptoWarmupEcc;
    }

    if (!scratch.close()) result.failed_mask |= kCryptoWarmupScratch;
    return result;
}

#undef TK_CRYPTO_WARMUP_INLINE

} // namespace tk
