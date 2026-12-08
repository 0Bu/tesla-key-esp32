#pragma once

#include "logic/crypto_warmup.hpp"

#include <psa/crypto.h>
#include <type_traits>

#if defined(ESP_PLATFORM)
#include <esp_heap_caps.h>
#endif

namespace tk {

static_assert(std::is_same_v<psa_key_id_t, std::uint32_t>,
              "PSA key ID ABI must match logic/crypto_warmup.hpp");
static_assert(PSA_KEY_ID_NULL == 0,
              "PSA_KEY_ID_NULL must be zero for ScopedKey cleanup");
static_assert(PSA_SUCCESS == kCryptoWarmupPsaSuccess,
              "PSA_SUCCESS constant drifted from logic/crypto_warmup.hpp");
static_assert(PSA_ERROR_INVALID_SIGNATURE == kCryptoWarmupPsaInvalidSignature,
              "PSA_ERROR_INVALID_SIGNATURE constant drifted from logic/crypto_warmup.hpp");

namespace crypto_warmup_detail {

template <class AllocFn, class FreeFn>
struct PsaWarmupOps {
    AllocFn alloc_fn;
    FreeFn free_fn;

    std::int32_t init() noexcept { return static_cast<std::int32_t>(psa_crypto_init()); }
    void* alloc_dma(std::size_t bytes) noexcept(noexcept(alloc_fn(bytes))) {
        return alloc_fn(bytes);
    }
    void free_dma(void* ptr) noexcept(noexcept(free_fn(ptr))) { free_fn(ptr); }

    std::int32_t hash(CryptoWarmupHashAlg alg, const std::uint8_t* in, std::size_t in_len,
                      std::uint8_t* out, std::size_t out_cap, std::size_t* out_len) noexcept {
        static_assert(static_cast<std::size_t>(CryptoWarmupHashAlg::Sha256) == 0 &&
                      static_cast<std::size_t>(CryptoWarmupHashAlg::Sha384) == 1 &&
                      static_cast<std::size_t>(CryptoWarmupHashAlg::Sha1) == 2);
        static constexpr psa_algorithm_t kPsaAlgs[] = {
            PSA_ALG_SHA_256,
            PSA_ALG_SHA_384,
            PSA_ALG_SHA_1,
        };
        const auto idx = static_cast<std::size_t>(alg);
        if (idx >= sizeof(kPsaAlgs) / sizeof(kPsaAlgs[0])) {
            return static_cast<std::int32_t>(PSA_ERROR_INVALID_ARGUMENT);
        }
        return static_cast<std::int32_t>(
            psa_hash_compute(kPsaAlgs[idx], in, in_len, out, out_cap, out_len));
    }

    static std::int32_t import_volatile_key_(psa_key_type_t type, psa_key_usage_t usage,
                                             psa_algorithm_t alg, const std::uint8_t* data,
                                             std::size_t len, std::uint32_t* key_id) noexcept {
        psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attr, type);
        psa_set_key_usage_flags(&attr, usage);
        psa_set_key_algorithm(&attr, alg);
        const psa_status_t st = psa_import_key(&attr, data, len, key_id);
        psa_reset_key_attributes(&attr);
        return static_cast<std::int32_t>(st);
    }

    std::int32_t import_aes_gcm(const std::uint8_t* key_bytes, std::size_t key_len,
                                std::uint32_t* key_id) noexcept {
        return import_volatile_key_(PSA_KEY_TYPE_AES, PSA_KEY_USAGE_ENCRYPT, PSA_ALG_GCM,
                                    key_bytes, key_len, key_id);
    }

    std::int32_t aead_gcm_encrypt(std::uint32_t key_id,
                                  const std::uint8_t* nonce, std::size_t nonce_len,
                                  const std::uint8_t* plain, std::size_t plain_len,
                                  std::uint8_t* out, std::size_t out_cap,
                                  std::size_t* out_len) noexcept {
        return static_cast<std::int32_t>(psa_aead_encrypt(
            key_id, PSA_ALG_GCM, nonce, nonce_len, nullptr, 0, plain, plain_len,
            out, out_cap, out_len));
    }

    std::int32_t import_rsa_verify(const std::uint8_t* der, std::size_t der_len,
                                   std::uint32_t* key_id) noexcept {
        return import_volatile_key_(PSA_KEY_TYPE_RSA_PUBLIC_KEY, PSA_KEY_USAGE_VERIFY_HASH,
                                    PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256),
                                    der, der_len, key_id);
    }

    std::int32_t rsa_verify_sha256(std::uint32_t key_id,
                                   const std::uint8_t* hash, std::size_t hash_len,
                                   const std::uint8_t* sig, std::size_t sig_len) noexcept {
        return static_cast<std::int32_t>(psa_verify_hash(
            key_id, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256), hash, hash_len, sig, sig_len));
    }

    std::int32_t import_p256_public(const std::uint8_t* pub, std::size_t pub_len,
                                    std::uint32_t* key_id) noexcept {
        return import_volatile_key_(PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1),
                                    PSA_KEY_USAGE_VERIFY_HASH, PSA_ALG_ECDSA_ANY,
                                    pub, pub_len, key_id);
    }

    std::int32_t destroy_key(std::uint32_t key_id) noexcept {
        return static_cast<std::int32_t>(psa_destroy_key(key_id));
    }
};

} // namespace crypto_warmup_detail

template <class AllocFn, class FreeFn>
#if defined(__GNUC__)
__attribute__((always_inline))
#endif
inline CryptoWarmupResult warm_crypto_runtime_with(AllocFn&& alloc_dma, FreeFn&& free_dma) noexcept {
    crypto_warmup_detail::PsaWarmupOps<std::decay_t<AllocFn>, std::decay_t<FreeFn>> ops{
        static_cast<AllocFn&&>(alloc_dma),
        static_cast<FreeFn&&>(free_dma),
    };
    return run_crypto_warmup(ops);
}

#if defined(ESP_PLATFORM)
inline CryptoWarmupResult warm_crypto_runtime() noexcept {
    return warm_crypto_runtime_with(
        [](std::size_t bytes) noexcept {
            return heap_caps_malloc(bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        },
        [](void* ptr) noexcept { heap_caps_free(ptr); });
}
#endif

} // namespace tk
