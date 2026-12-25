#include "vellum/crypto/store.hpp"

#include <algorithm>
#include <limits>
#include <memory>

#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/ecdsa.hpp"
#include "vellum/crypto/primitives.hpp"

#ifdef _WIN32
#include "store_win.hpp"
#endif

namespace vellum::crypto {

#ifdef _WIN32
namespace {

struct Store {
  HCERTSTORE value;
  explicit Store(HCERTSTORE store) : value(store) {}
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  ~Store() {
    if (value)
      CertCloseStore(value, 0);
  }
};

using Cert = std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)>;
using Chain = std::unique_ptr<const CERT_CHAIN_CONTEXT, decltype(&CertFreeCertificateChain)>;

struct PrivateKey {
  HCRYPTPROV_OR_NCRYPT_KEY_HANDLE handle{};
  DWORD key_spec{};
  BOOL owned{};
  PrivateKey() = default;
  PrivateKey(const PrivateKey&) = delete;
  PrivateKey& operator=(const PrivateKey&) = delete;
  ~PrivateKey() {
    if (!owned)
      return;
    if (key_spec == CERT_NCRYPT_KEY_SPEC) {
      NCryptFreeObject(handle);
    } else {
      CryptReleaseContext(handle, 0);
    }
  }
};

Error os_error(std::string_view operation, DWORD status = GetLastError()) {
  return {ErrorCode::IoError, 0,
          std::string(operation) + " failed (" + std::to_string(status) + ")"};
}

DerView encoded(PCCERT_CONTEXT context) {
  return std::as_bytes(std::span(context->pbCertEncoded, context->cbCertEncoded));
}

std::string fingerprint(PCCERT_CONTEXT context) {
  constexpr char hex[] = "0123456789ABCDEF";
  std::string id;
  id.reserve(64);
  for (auto b : sha256(encoded(context))) {
    const auto value = std::to_integer<unsigned>(b);
    id.push_back(hex[value >> 4]);
    id.push_back(hex[value & 15U]);
  }
  return id;
}

Chain build_chain(PCCERT_CONTEXT cert, HCERTSTORE additional, FILETIME* time, bool timestamp) {
  CERT_CHAIN_PARA parameters{};
  parameters.cbSize = sizeof(parameters);
  // Require a signing purpose throughout the Windows path, including issuers
  // found only in the OS cache. The TSA path has its own exclusive purpose.
  char document[] = "1.3.6.1.5.5.7.3.36";
  char microsoft[] = "1.3.6.1.4.1.311.10.3.12";
  char adobe[] = "1.2.840.113583.1.1.5";
  char tsa[] = "1.3.6.1.5.5.7.3.8";
  LPSTR usages[] = {document, microsoft, adobe, tsa};
  parameters.RequestedUsage.dwType = USAGE_MATCH_TYPE_OR;
  parameters.RequestedUsage.Usage.cUsageIdentifier = timestamp ? 1 : 3;
  parameters.RequestedUsage.Usage.rgpszUsageIdentifier = usages + (timestamp ? 3 : 0);
  PCCERT_CHAIN_CONTEXT result = nullptr;
  // Untrusted files must never trigger network lookups or root store updates.
  constexpr DWORD flags = CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL | CERT_CHAIN_DISABLE_AIA |
                          CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE;
  if (!CertGetCertificateChain(nullptr, cert, time, additional, &parameters, flags, nullptr,
                               &result)) {
    return {nullptr, CertFreeCertificateChain};
  }
  return {result, CertFreeCertificateChain};
}

bool has_private_key(PCCERT_CONTEXT cert) {
  // Do not open a provider, prompt for a PIN or use a key during enumeration.
  DWORD size = 0;
  return CertGetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, nullptr, &size) ||
         CertGetCertificateContextProperty(cert, CERT_KEY_CONTEXT_PROP_ID, nullptr, &size) ||
         CertGetCertificateContextProperty(cert, CERT_NCRYPT_KEY_HANDLE_PROP_ID, nullptr, &size);
}

struct Hash {
  LPCWSTR name;
  ALG_ID id;
  DWORD size;
};

Result<DerBytes> sign_cng(const PrivateKey& key, Hash hash, DerView digest, bool ec, bool pss) {
  BCRYPT_PSS_PADDING_INFO pss_info{hash.name, hash.size};
  BCRYPT_PKCS1_PADDING_INFO pkcs_info{hash.name};
  const DWORD flags = ec ? 0 : pss ? NCRYPT_PAD_PSS_FLAG : NCRYPT_PAD_PKCS1_FLAG;
  void* padding = ec    ? nullptr
                  : pss ? static_cast<void*>(&pss_info)
                        : static_cast<void*>(&pkcs_info);
  DWORD count = 0;
  const auto sign = [&](PBYTE output, DWORD capacity) {
    return NCryptSignHash(key.handle, padding,
                          reinterpret_cast<PBYTE>(const_cast<std::byte*>(digest.data())), hash.size,
                          output, capacity, &count, flags);
  };
  auto status = sign(nullptr, 0);
  if (status != ERROR_SUCCESS)
    return os_error("NCryptSignHash", static_cast<DWORD>(status));
  if (count == 0 || count > 16384) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "Unsupported CNG signature length"};
  }
  DerBytes result(count);
  status = sign(reinterpret_cast<PBYTE>(result.data()), count);
  if (status != ERROR_SUCCESS)
    return os_error("NCryptSignHash", static_cast<DWORD>(status));
  if (!count || count > result.size() || (ec && count != 64 && count != 96)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid CNG signature length"};
  }
  result.resize(count);
  if (ec) {
    // CNG returns fixed-width r || s. CMS carries their DER SEQUENCE instead.
    const DerView raw(result);
    return der_sequence({der_integer(raw.first(count / 2)), der_integer(raw.last(count / 2))});
  }
  return result;
}

Result<DerBytes> sign_capi(const PrivateKey& key, Hash hash, DerView digest) {
  struct HashHandle {
    HCRYPTHASH handle{};
    ~HashHandle() {
      if (handle)
        CryptDestroyHash(handle);
    }
  } state;
  if (!CryptCreateHash(key.handle, hash.id, 0, 0, &state.handle) ||
      !CryptSetHashParam(state.handle, HP_HASHVAL, reinterpret_cast<const BYTE*>(digest.data()),
                         0)) {
    return os_error("CryptoAPI digest import");
  }
  DWORD count = 0;
  if (!CryptSignHashW(state.handle, key.key_spec, nullptr, 0, nullptr, &count)) {
    return os_error("CryptSignHashW");
  }
  if (count == 0 || count > 16384) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "Unsupported CryptoAPI signature length"};
  }
  DerBytes result(count);
  if (!CryptSignHashW(state.handle, key.key_spec, nullptr, 0,
                      reinterpret_cast<PBYTE>(result.data()), &count)) {
    return os_error("CryptSignHashW");
  }
  result.resize(count);
  std::ranges::reverse(result);  // CryptoAPI RSA integers are little-endian.
  return result;
}

}  // namespace

Result<std::vector<StoreCertificate>> list_signing_certificates() {
  Store store{CertOpenSystemStoreW(0, L"MY")};
  if (!store.value)
    return os_error("CertOpenSystemStoreW");
  return detail::list_store_certificates(store.value);
}

Result<std::vector<StoreCertificate>> detail::list_store_certificates(HCERTSTORE store) {
  std::vector<StoreCertificate> result;
  Cert cert{nullptr, CertFreeCertificateContext};
  while (true) {
    // CertEnumCertificatesInStore releases its previous context, including on error.
    cert.reset(CertEnumCertificatesInStore(store, cert.release()));
    if (!cert)
      break;
    if (!has_private_key(cert.get()))
      continue;
    auto parsed = parse_x509_certificate(encoded(cert.get()));
    if (!parsed || !parsed.value().can_sign || !parsed.value().document_usage ||
        parsed.value().unsupported_critical)
      continue;
    StoreCertificate entry{fingerprint(cert.get()), std::move(parsed.value()), {}};
    auto chain = build_chain(cert.get(), store, nullptr, false);
    if (chain && chain->cChain) {
      auto* path = chain->rgpChain[0];
      for (DWORD i = 1; i < path->cElement; ++i) {
        auto issuer = parse_x509_certificate(encoded(path->rgpElement[i]->pCertContext));
        if (issuer)
          entry.chain.push_back(std::move(issuer.value()));
      }
    }
    result.push_back(std::move(entry));
  }
  const auto status = GetLastError();
  if (status != static_cast<DWORD>(CRYPT_E_NOT_FOUND) && status != ERROR_NO_MORE_FILES) {
    return os_error("CertEnumCertificatesInStore", status);
  }
  return result;
}

Result<DerBytes> store_sign(std::string_view id, DigestAlgorithm algorithm, DerView digest,
                            bool pss) {
  Store store{CertOpenSystemStoreW(0, L"MY")};
  if (!store.value)
    return os_error("CertOpenSystemStoreW");
  return detail::sign_store_digest(store.value, id, algorithm, digest, pss);
}

Result<DerBytes> detail::sign_store_digest(HCERTSTORE store, std::string_view id,
                                           DigestAlgorithm algorithm, DerView digest, bool pss) {
  Hash hash{};
  switch (algorithm) {
    case DigestAlgorithm::Sha256:
      hash = {BCRYPT_SHA256_ALGORITHM, CALG_SHA_256, 32};
      break;
    case DigestAlgorithm::Sha384:
      hash = {BCRYPT_SHA384_ALGORITHM, CALG_SHA_384, 48};
      break;
    case DigestAlgorithm::Sha512:
      hash = {BCRYPT_SHA512_ALGORITHM, CALG_SHA_512, 64};
      break;
    case DigestAlgorithm::Sha1:
      return Error{ErrorCode::UnsupportedEncryption, 0, "SHA-1 signing is disabled"};
  }
  if (!hash.size || digest.size() != hash.size || id.size() != 64) {
    return Error{ErrorCode::SyntaxError, 0,
                 "Expected SHA-256 certificate ID and matching digest size"};
  }
  Cert cert{nullptr, CertFreeCertificateContext};
  while (true) {
    cert.reset(CertEnumCertificatesInStore(store, cert.release()));
    if (!cert)
      return Error{ErrorCode::NotFound, 0, "Signing certificate not found in MY"};
    if (fingerprint(cert.get()) == id)
      break;
  }
  auto parsed = parse_x509_certificate(encoded(cert.get()));
  if (!parsed)
    return parsed.error();
  const auto& leaf = parsed.value();
  const bool ec = static_cast<bool>(leaf.ec_public_key);
  if (!leaf.can_sign || !leaf.document_usage || leaf.unsupported_critical || (pss && ec) ||
      (!pss && leaf.pss_only) ||
      (leaf.pss_constraints &&
       !leaf.pss_constraints->permits(algorithm, algorithm, digest.size()))) {
    return Error{ErrorCode::UnsupportedEncryption, 0,
                 "Certificate incompatible with signing request"};
  }
  PrivateKey key;
  constexpr DWORD flags = CRYPT_ACQUIRE_PREFER_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_COMPARE_KEY_FLAG |
                          CRYPT_ACQUIRE_CACHE_FLAG | CRYPT_ACQUIRE_NO_HEALING;
  if (!CryptAcquireCertificatePrivateKey(cert.get(), flags, nullptr, &key.handle, &key.key_spec,
                                         &key.owned)) {
    return os_error("CryptAcquireCertificatePrivateKey");
  }
  const bool cng = key.key_spec == CERT_NCRYPT_KEY_SPEC;
  if (!cng && (ec || pss)) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "ECDSA and RSA-PSS require a CNG provider"};
  }
  auto result = cng ? sign_cng(key, hash, digest, ec, pss) : sign_capi(key, hash, digest);
  if (!result)
    return result.error();
  // CryptoAPI skips COMPARE_KEY for cached handles. Check that the returned
  // signature actually matches the selected certificate in every provider.
  const bool valid = ec ? ecdsa_verify(*leaf.ec_public_key, algorithm, digest, result.value())
                     : pss
                         ? rsa_verify_pss(leaf.public_key, algorithm, digest, result.value())
                         : rsa_verify_pkcs1_v15(leaf.public_key, algorithm, digest, result.value());
  if (!valid) {
    return Error{ErrorCode::AuthenticationFailed, 0,
                 "Provider signature does not match certificate"};
  }
  return result;
}

bool store_trusted(const X509Certificate& leaf, std::span<const X509Certificate> issuers,
                   std::int64_t unix_time) {
  constexpr std::int64_t epoch_delta = 11644473600LL;
  constexpr std::int64_t ticks_per_second = 10000000LL;
  if (unix_time < -epoch_delta ||
      unix_time > std::numeric_limits<std::int64_t>::max() / ticks_per_second - epoch_delta ||
      leaf.raw_der.empty() || leaf.raw_der.size() > std::numeric_limits<DWORD>::max())
    return false;
  const auto ticks = static_cast<std::uint64_t>((unix_time + epoch_delta) * ticks_per_second);
  FILETIME time{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
  Cert cert{CertCreateCertificateContext(X509_ASN_ENCODING,
                                         reinterpret_cast<const BYTE*>(leaf.raw_der.data()),
                                         static_cast<DWORD>(leaf.raw_der.size())),
            CertFreeCertificateContext};
  Store additional{
      CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr)};
  if (!cert || !additional.value)
    return false;
  for (const auto& issuer : issuers) {
    if (issuer.raw_der.size() > std::numeric_limits<DWORD>::max() ||
        !CertAddEncodedCertificateToStore(additional.value, X509_ASN_ENCODING,
                                          reinterpret_cast<const BYTE*>(issuer.raw_der.data()),
                                          static_cast<DWORD>(issuer.raw_der.size()),
                                          CERT_STORE_ADD_USE_EXISTING, nullptr))
      return false;
  }
  auto chain = build_chain(cert.get(), additional.value, &time, leaf.timestamp_only);
  if (!chain || chain->TrustStatus.dwErrorStatus != CERT_TRUST_NO_ERROR)
    return false;
  CERT_CHAIN_POLICY_PARA policy{};
  policy.cbSize = sizeof(policy);
  CERT_CHAIN_POLICY_STATUS status{};
  status.cbSize = sizeof(status);
  return CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, chain.get(), &policy, &status) &&
         status.dwError == ERROR_SUCCESS;
}

#else

Result<std::vector<StoreCertificate>> list_signing_certificates() {
  return Error{ErrorCode::NotImplemented, 0, "Windows certificate store is unavailable"};
}

Result<DerBytes> store_sign(std::string_view, DigestAlgorithm, DerView, bool) {
  return Error{ErrorCode::NotImplemented, 0, "Windows certificate store is unavailable"};
}

bool store_trusted(const X509Certificate&, std::span<const X509Certificate>, std::int64_t) {
  return false;
}

#endif

}  // namespace vellum::crypto
