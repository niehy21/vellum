#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// These SDK declarations require the Windows base types above.
#include <ncrypt.h>
#include <wincrypt.h>

#include "vellum/crypto/store.hpp"

namespace vellum::crypto::detail {

// The caller retains ownership of the open store. A memory store can be used
// to exercise the complete provider path without installing any certificates.
[[nodiscard]] Result<std::vector<StoreCertificate>> list_store_certificates(HCERTSTORE store);
[[nodiscard]] Result<std::vector<std::byte>> sign_store_digest(HCERTSTORE store,
                                                               std::string_view id,
                                                               DigestAlgorithm algorithm,
                                                               std::span<const std::byte> digest,
                                                               bool pss);

}  // namespace vellum::crypto::detail
#endif
