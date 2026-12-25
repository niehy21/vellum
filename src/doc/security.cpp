#include "vellum/doc/security.hpp"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace vellum::doc {
namespace {

using Byte = std::byte;
using Bytes = std::vector<Byte>;
using View = std::span<const Byte>;
using MutableView = std::span<Byte>;
using Hash = std::array<Byte, 32>;
using cos::CosDict;
using cos::CosObject;

// Only borrow a fixed-size buffer or a vector whose size won't change.
struct Wipe {
  MutableView data;
  ~Wipe() { crypto::secure_zero(data); }
};

View bytes(std::string_view text) {
  return std::as_bytes(std::span(text));
}

Bytes concatenate(std::initializer_list<View> parts) {
  std::size_t size = 0;
  for (auto part : parts) {
    size += part.size();
  }
  Bytes result;
  result.reserve(size);
  for (auto part : parts) {
    if (!part.empty()) {
      result.insert(result.end(), part.begin(), part.end());
    }
  }
  return result;
}

void little_endian(MutableView output, std::uint32_t value) {
  for (auto& b : output) {
    b = static_cast<Byte>(value & 0xffU);
    value >>= 8;
  }
}

View binary_entry(const CosDict& dict, std::string_view name) {
  const auto* value = dict.get(name);
  const auto* str = value ? value->as_string() : nullptr;
  return str ? bytes(str->bytes) : View{};
}

void set_binary(CosDict& dict, std::string name, View input) {
  std::string value(reinterpret_cast<const char*>(input.data()), input.size());
  dict.set(std::move(name), CosObject::make_string(std::move(value), true));
}

Error unsupported(std::string message) {
  return {ErrorCode::UnsupportedEncryption, 0, std::move(message)};
}

Error bad_password() {
  return {ErrorCode::AuthenticationFailed, 0, "Incorrect PDF password"};
}

int version_for(int revision) {
  switch (revision) {
    case 2:
      return 1;
    case 3:
      return 2;
    case 4:
      return 4;
    case 5:
    case 6:
      return 5;
    default:
      return 0;
  }
}

std::size_t key_size(const EncryptionInfo& info) {
  return static_cast<std::size_t>(info.key_bits / 8);
}

// ISO 32000-2 Algorithms 2-7, revisions 2 to 4.
constexpr std::string_view padding{
    "\x28\xbf\x4e\x5e\x4e\x75\x8a\x41\x64\x00\x4e\x56\xff\xfa\x01\x08"
    "\x2e\x2e\x00\xb6\xd0\x68\x3e\x80\x2f\x0c\xa9\xfe\x64\x53\x69\x7a",
    32};

std::array<Byte, 32> pad_password(std::string_view password) {
  std::array<Byte, 32> result{};
  const auto prefix = bytes(password.substr(0, result.size()));
  const auto tail = bytes(padding).first(result.size() - prefix.size());
  std::ranges::copy(tail, std::ranges::copy(prefix, result.begin()).out);
  return result;
}

// The same sequence is applied in reverse order when recovering the padded
// user password from /O with the owner password.
Result<Bytes> rc4_rounds(View key, View input, int revision, bool reverse) {
  const int count = revision == 2 ? 1 : 20;
  Bytes round_key(key.size());
  Wipe wipe_key{round_key};
  Bytes output;
  for (int i = 0; i < count; ++i) {
    const auto mask = static_cast<Byte>(reverse ? count - 1 - i : i);
    std::ranges::transform(key, round_key.begin(), [mask](Byte b) { return b ^ mask; });
    auto next = crypto::rc4_crypt(round_key, input);
    if (!next) {
      return next.error();
    }
    output = std::move(next.value());
    input = output;
  }
  return output;
}

Result<Bytes> owner_transform(const EncryptionInfo& info, std::string_view owner, View input,
                              bool reverse) {
  auto padded = pad_password(owner);
  Wipe wipe_password{padded};
  auto digest = crypto::md5(padded);
  Wipe wipe_digest{digest};
  if (info.R >= 3) {
    // Algorithm 3 hashes all 16 bytes even for a shorter RC4 key.
    for (int i = 0; i < 50; ++i) {
      digest = crypto::md5(digest);
    }
  }
  return rc4_rounds(View(digest).first(key_size(info)), input, info.R, reverse);
}

void legacy_file_key(const EncryptionInfo& info, View padded_user, View owner_entry, View id,
                     MutableView key) {
  std::array<Byte, 4> permissions{};
  little_endian(permissions, static_cast<std::uint32_t>(info.permissions));
  const auto suffix = !info.encrypt_metadata ? bytes("\xff\xff\xff\xff") : View{};
  auto message = concatenate({padded_user, owner_entry, permissions, id, suffix});
  auto digest = crypto::md5(message);
  crypto::secure_zero(MutableView(message).first(padded_user.size()));
  Wipe wipe_digest{digest};
  const auto prefix = View(digest).first(key.size());
  if (info.R >= 3) {
    for (int i = 0; i < 50; ++i) {
      digest = crypto::md5(prefix);
    }
  }
  std::ranges::copy(prefix, key.begin());
}

Result<Bytes> legacy_user_entry(int revision, View key, View id) {
  if (revision == 2) {
    return crypto::rc4_crypt(key, bytes(padding));
  }
  auto digest = crypto::md5(concatenate({bytes(padding), id}));
  return rc4_rounds(key, digest, revision, false);
}

Result<void> create_legacy(const EncryptionInfo& info, CosDict& dict, View id,
                           std::string_view user, std::string_view owner, MutableView key) {
  auto padded = pad_password(user);
  Wipe wipe_password{padded};
  auto o = owner_transform(info, owner, padded, false);
  if (!o) {
    return o.error();
  }
  legacy_file_key(info, padded, o.value(), id, key);
  auto u = legacy_user_entry(info.R, key, id);
  if (!u) {
    return u.error();
  }
  // Algorithm 5 permits arbitrary padding in the last 16 bytes.
  u.value().resize(32);
  set_binary(dict, "O", o.value());
  set_binary(dict, "U", u.value());
  return {};
}

Result<void> authenticate_legacy(EncryptionInfo& info, const CosDict& dict, View id,
                                 std::string_view password, MutableView key) {
  const auto o = binary_entry(dict, "O");
  const auto u = binary_entry(dict, "U");
  if (o.size() != 32 || u.size() != 32) {
    return Error{ErrorCode::SyntaxError, 0, "Expected 32-byte /O and /U entries"};
  }
  auto recovered = owner_transform(info, password, o, true);
  if (!recovered) {
    return recovered.error();
  }
  Wipe wipe_recovered{recovered.value()};
  auto padded = pad_password(password);
  Wipe wipe_password{padded};
  for (bool owner : {true, false}) {
    legacy_file_key(info, owner ? View(recovered.value()) : View(padded), o, id, key);
    auto candidate = legacy_user_entry(info.R, key, id);
    if (!candidate) {
      return candidate.error();
    }
    if (crypto::constant_time_equal(candidate.value(), u.first(candidate.value().size()))) {
      info.authenticated_as_owner = owner;
      return {};
    }
  }
  return bad_password();
}

// R5 and R6 share the initial SHA-256 digest and key wrapping scheme.
Hash initial_hash(std::string_view password, View salt, View user_data) {
  auto input = concatenate({bytes(password.substr(0, 127)), salt, user_data});
  Wipe wipe{input};
  return crypto::sha256(input);
}

}  // namespace

Result<Hash> algorithm_2b(std::string_view password, View salt, View user_data) {
  if (salt.size() != 8 || (!user_data.empty() && user_data.size() != 48)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid Algorithm 2.B salt or user entry length"};
  }
  password = password.substr(0, 127);
  auto initial = initial_hash(password, salt, user_data);
  Wipe wipe_initial{initial};
  std::array<Byte, 64> k{};
  Wipe wipe_k{k};
  std::ranges::copy(initial, k.begin());
  std::size_t length = initial.size();
  // The 64 repetitions are always block-aligned. Reuse a single allocation
  // across rounds even though the selected SHA-2 digest length varies.
  Bytes buffer(64 * (password.size() + k.size() + user_data.size()));
  Wipe wipe_buffer{buffer};
  for (unsigned round = 1;; ++round) {
    const auto block_size = password.size() + length + user_data.size();
    auto out = std::ranges::copy(bytes(password), buffer.begin()).out;
    out = std::ranges::copy(View(k).first(length), out).out;
    std::ranges::copy(user_data, out);
    for (std::size_t size = block_size; size < 64 * block_size; size *= 2) {
      std::memcpy(buffer.data() + size, buffer.data(), size);
    }
    auto encrypted = crypto::aes_128_cbc_encrypt_nopad(View(k).first(16), View(k).subspan(16, 16),
                                                       View(buffer).first(64 * block_size));
    if (!encrypted) {
      return encrypted.error();
    }
    const View e = encrypted.value();
    // 256 == 1 (mod 3), so summing the bytes gives the same remainder as
    // reducing the first 128-bit big-endian integer.
    unsigned sum = 0;
    for (const auto b : e.first(16)) {
      sum += std::to_integer<unsigned>(b);
    }
    const auto update = [&](auto digest) {
      length = digest.size();
      std::ranges::copy(digest, k.begin());
      crypto::secure_zero(digest);
    };
    switch (sum % 3) {
      case 0:
        update(crypto::sha256(e));
        break;
      case 1:
        update(crypto::sha384(e));
        break;
      default:
        update(crypto::sha512(e));
        break;
    }
    if (round >= 64 && std::to_integer<unsigned>(e.back()) <= round - 32) {
      Hash result{};
      std::ranges::copy(View(k).first(result.size()), result.begin());
      return result;
    }
  }
}

namespace {

constexpr std::array<Byte, 16> zero_iv{};

Result<Hash> password_hash(int revision, std::string_view password, View salt, View user_data) {
  if (revision == 5) {
    return initial_hash(password, salt, user_data);
  }
  return algorithm_2b(password, salt, user_data);
}

// Algorithm 10. The final four bytes are random and ignored on validation.
std::array<Byte, 16> permission_block(const EncryptionInfo& info) {
  std::array<Byte, 16> block{};
  little_endian(MutableView(block).first(4), static_cast<std::uint32_t>(info.permissions));
  std::fill_n(block.begin() + 4, 4, Byte{0xff});
  block[8] = info.encrypt_metadata ? Byte{'T'} : Byte{'F'};
  block[9] = Byte{'a'};
  block[10] = Byte{'d'};
  block[11] = Byte{'b'};
  return block;
}

// Algorithms 8 and 9 produce /U and /UE first. Both owner hashes then bind
// the complete /U, including its two independent salts.
Result<void> create_aes256(const EncryptionInfo& info, CosDict& dict, std::string_view user,
                           std::string_view owner, MutableView key, crypto::RandomSource& rng) {
  auto generated = rng.fill(key);
  if (!generated) {
    return generated.error();
  }
  for (bool is_owner : {false, true}) {
    const auto password = is_owner ? owner : user;
    const auto user_data = is_owner ? binary_entry(dict, "U") : View{};
    std::array<Byte, 16> salts{};
    generated = rng.fill(salts);
    if (!generated) {
      return generated.error();
    }
    auto check = password_hash(info.R, password, View(salts).first(8), user_data);
    if (!check) {
      return check.error();
    }
    auto wrapping_key = password_hash(info.R, password, View(salts).last(8), user_data);
    if (!wrapping_key) {
      return wrapping_key.error();
    }
    Wipe wipe{wrapping_key.value()};
    auto wrapped = crypto::aes_256_cbc_encrypt_nopad(wrapping_key.value(), zero_iv, key);
    if (!wrapped) {
      return wrapped.error();
    }
    set_binary(dict, is_owner ? "O" : "U", concatenate({check.value(), salts}));
    set_binary(dict, is_owner ? "OE" : "UE", wrapped.value());
  }
  auto block = permission_block(info);
  generated = rng.fill(MutableView(block).last(4));
  if (!generated) {
    return generated.error();
  }
  auto perms = crypto::aes_256_ecb_encrypt(key, block);
  if (!perms) {
    return perms.error();
  }
  set_binary(dict, "Perms", perms.value());
  return {};
}

Result<void> authenticate_aes256(EncryptionInfo& info, const CosDict& dict,
                                 std::string_view password, MutableView key) {
  const auto o = binary_entry(dict, "O");
  const auto u = binary_entry(dict, "U");
  const auto oe = binary_entry(dict, "OE");
  const auto ue = binary_entry(dict, "UE");
  const auto perms = binary_entry(dict, "Perms");
  if (o.size() != 48 || u.size() != 48 || oe.size() != 32 || ue.size() != 32 ||
      perms.size() != 16) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid AES-256 password or permissions entry"};
  }
  // Algorithm 2.A checks the owner password first.
  for (bool owner : {true, false}) {
    const auto entry = owner ? o : u;
    const auto user_data = owner ? u : View{};
    auto check = password_hash(info.R, password, entry.subspan(32, 8), user_data);
    if (!check) {
      return check.error();
    }
    if (!crypto::constant_time_equal(check.value(), entry.first(32))) {
      continue;
    }
    auto wrapping_key = password_hash(info.R, password, entry.last(8), user_data);
    if (!wrapping_key) {
      return wrapping_key.error();
    }
    Wipe wipe{wrapping_key.value()};
    auto unwrapped =
        crypto::aes_256_cbc_decrypt_nopad(wrapping_key.value(), zero_iv, owner ? oe : ue);
    if (!unwrapped) {
      return unwrapped.error();
    }
    Wipe wipe_unwrapped{unwrapped.value()};
    auto plain = crypto::aes_256_ecb_decrypt(unwrapped.value(), perms);
    if (!plain) {
      return plain.error();
    }
    const auto expected = permission_block(info);
    if (!crypto::constant_time_equal(View(plain.value()).first(12), View(expected).first(12))) {
      return Error{ErrorCode::AuthenticationFailed, 0, "PDF /Perms validation failed"};
    }
    std::ranges::copy(unwrapped.value(), key.begin());
    info.authenticated_as_owner = owner;
    return {};
  }
  return bad_password();
}

Result<CosDict> encryption_dictionary(const EncryptOptions& options) {
  int revision = 0;
  if (options.revision) {
    revision = *options.revision;
  } else if (options.key_bits == 40) {
    revision = 2;
  } else if (options.key_bits == 128) {
    revision = options.use_aes || !options.encrypt_metadata ? 4 : 3;
  } else if (options.key_bits == 256) {
    revision = 6;
  } else {
    return unsupported("Expected a 40, 128, or 256 bit PDF key");
  }

  const int version = version_for(revision);
  if (version == 0) {
    return unsupported("Expected PDF Standard security handler revision 2 through 6");
  }
  if (revision < 4 && !options.encrypt_metadata) {
    return unsupported("Unencrypted metadata requires security handler revision 4 or later");
  }
  const int bits = revision == 2 ? 40 : revision <= 4 ? 128 : 256;
  CosDict dict;
  dict.set("Filter", CosObject::make_name("Standard"));
  dict.set("V", CosObject::make_int(version));
  dict.set("R", CosObject::make_int(revision));
  dict.set("P", CosObject::make_int(options.permissions));
  if (revision >= 3) {
    dict.set("Length", CosObject::make_int(bits));
  }
  if (revision >= 4) {
    CosDict std_cf;
    std_cf.set("AuthEvent", CosObject::make_name("DocOpen"));
    const auto* method = revision >= 5 ? "AESV3" : options.use_aes ? "AESV2" : "V2";
    std_cf.set("CFM", CosObject::make_name(method));
    std_cf.set("Length", CosObject::make_int(bits / 8));
    CosDict filters;
    filters.set("StdCF", CosObject::make_dict(std::move(std_cf)));
    dict.set("CF", CosObject::make_dict(std::move(filters)));
    dict.set("StmF", CosObject::make_name("StdCF"));
    dict.set("StrF", CosObject::make_name("StdCF"));
    dict.set("EncryptMetadata", CosObject::make_bool(options.encrypt_metadata));
  }
  return dict;
}

}  // namespace

StandardSecurityHandler::~StandardSecurityHandler() {
  crypto::secure_zero(key_);
}

Result<CipherMethod> StandardSecurityHandler::crypt_filter(std::string_view name) const {
  if (name == "Identity") {
    return CipherMethod::Identity;
  }
  const auto* cf = dictionary_.get("CF");
  const auto* entry = cf && cf->is_dict() ? cf->as_dict()->get(name) : nullptr;
  const auto* filter = entry ? entry->as_dict() : nullptr;
  if (!filter) {
    return unsupported("Undefined PDF crypt filter");
  }
  const auto method = filter->get_name("CFM");
  if (!method && filter->contains("CFM")) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a crypt filter /CFM name"};
  }
  if (!method || *method == "None") {
    return CipherMethod::Identity;
  }
  // Standard crypt filters count key bytes. The outer /Length counts bits.
  if (filter->contains("Length") && filter->get_int("Length") != info_.key_bits / 8) {
    return unsupported("Inconsistent /Length in Standard crypt filter");
  }
  if (filter->contains("AuthEvent") && filter->get_name("AuthEvent") != "DocOpen") {
    return unsupported("Standard crypt filter requires /DocOpen authentication");
  }
  if (*method == "V2" && info_.V == 4) {
    return CipherMethod::RC4;
  }
  if (*method == "AESV2" && info_.V == 4) {
    return CipherMethod::AESV2;
  }
  if (*method == "AESV3" && info_.V == 5) {
    return CipherMethod::AESV3;
  }
  return unsupported("Unsupported PDF crypt filter method for encryption version");
}

Result<void> StandardSecurityHandler::read_parameters() {
  if (dictionary_.get_name("Filter") != "Standard") {
    return unsupported("Expected /Filter /Standard");
  }
  const auto revision = dictionary_.get_int("R").value_or(0);
  if (revision < 2 || revision > 6) {
    return unsupported("Unsupported PDF Standard security handler revision");
  }
  info_.R = static_cast<int>(revision);
  info_.V = version_for(info_.R);
  if (dictionary_.get_int("V") != info_.V) {
    return unsupported("Unsupported /V and /R combination");
  }
  const auto p = dictionary_.get_int("P");
  if (!p || (!std::in_range<std::int32_t>(*p) && !std::in_range<std::uint32_t>(*p))) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a 32-bit /P value"};
  }
  info_.permissions = static_cast<std::int32_t>(*p);
  const auto length = dictionary_.get_int("Length");
  if (!length && dictionary_.contains("Length")) {
    return Error{ErrorCode::SyntaxError, 0, "Expected integer encryption key /Length"};
  }
  const int default_bits = info_.V <= 2 ? 40 : info_.V == 4 ? 128 : 256;
  const auto bits = length.value_or(default_bits);
  if (info_.V == 2 ? (bits < 40 || bits > 128 || bits % 8 != 0) : bits != default_bits) {
    return unsupported("Invalid key length for PDF encryption version");
  }
  info_.key_bits = static_cast<int>(bits);
  if (info_.V < 4) {
    info_.stream_method = info_.string_method = info_.embedded_file_method = CipherMethod::RC4;
    return {};
  }

  if (const auto* metadata = dictionary_.get("EncryptMetadata")) {
    if (!metadata->is_bool()) {
      return Error{ErrorCode::SyntaxError, 0, "Expected boolean /EncryptMetadata"};
    }
    info_.encrypt_metadata = *metadata->as_bool();
  }
  const auto select = [this](std::string_view field,
                             CipherMethod fallback) -> Result<CipherMethod> {
    if (const auto name = dictionary_.get_name(field)) {
      return crypt_filter(*name);
    }
    if (dictionary_.contains(field)) {
      return Error{ErrorCode::SyntaxError, 0, "Expected crypt filter name"};
    }
    return fallback;
  };
  auto stream = select("StmF", CipherMethod::Identity);
  auto string = select("StrF", CipherMethod::Identity);
  if (!stream || !string) {
    return !stream ? stream.error() : string.error();
  }
  auto embedded = select("EFF", stream.value());
  if (!embedded) {
    return embedded.error();
  }
  info_.stream_method = stream.value();
  info_.string_method = string.value();
  info_.embedded_file_method = embedded.value();
  return {};
}

Result<StandardSecurityHandler> StandardSecurityHandler::authenticate(const CosDict& dictionary,
                                                                      std::string_view first_id,
                                                                      std::string_view password) {
  StandardSecurityHandler handler;
  handler.dictionary_ = dictionary;
  auto parsed = handler.read_parameters();
  if (!parsed) {
    return parsed.error();
  }
  auto key = MutableView(handler.key_).first(key_size(handler.info_));
  auto authenticated =
      handler.info_.R < 5
          ? authenticate_legacy(handler.info_, dictionary, bytes(first_id), password, key)
          : authenticate_aes256(handler.info_, dictionary, password, key);
  if (!authenticated) {
    return authenticated.error();
  }
  return handler;
}

Result<StandardSecurityHandler> StandardSecurityHandler::create(const EncryptOptions& options,
                                                                std::string_view first_id,
                                                                crypto::RandomSource& rng) {
  auto dict = encryption_dictionary(options);
  if (!dict) {
    return dict.error();
  }
  StandardSecurityHandler handler;
  handler.dictionary_ = std::move(dict.value());
  auto parsed = handler.read_parameters();
  if (!parsed) {
    return parsed.error();
  }
  const auto& user = options.user_password;
  const auto& owner = options.owner_password.empty() ? user : options.owner_password;
  auto key = MutableView(handler.key_).first(key_size(handler.info_));
  auto created =
      handler.info_.R < 5
          ? create_legacy(handler.info_, handler.dictionary_, bytes(first_id), user, owner, key)
          : create_aes256(handler.info_, handler.dictionary_, user, owner, key, rng);
  if (!created) {
    return created.error();
  }
  return handler;
}

Result<Bytes> StandardSecurityHandler::decrypt(cos::CosRef ref, CipherMethod method,
                                               View data) const {
  return transform(ref, method, data, nullptr);
}

Result<Bytes> StandardSecurityHandler::encrypt(cos::CosRef ref, CipherMethod method, View data,
                                               crypto::RandomSource& rng) const {
  return transform(ref, method, data, &rng);
}

Result<Bytes> StandardSecurityHandler::transform(cos::CosRef ref, CipherMethod method, View data,
                                                 crypto::RandomSource* encrypt_rng) const {
  if (method == CipherMethod::Identity) {
    return Bytes(data.begin(), data.end());
  }
  View key = View(key_).first(key_size(info_));
  std::array<Byte, 16> digest{};
  Wipe wipe_digest{digest};
  if (info_.V < 5) {
    if (method != CipherMethod::RC4 && !(info_.V == 4 && method == CipherMethod::AESV2)) {
      return unsupported("Invalid cipher for legacy PDF encryption");
    }
    // Algorithm 1 uses the destination object number and generation, even
    // when a writer renumbers objects during a full rewrite.
    std::array<Byte, 5> object{};
    little_endian(MutableView(object).first(3), ref.obj_num);
    little_endian(MutableView(object).last(2), ref.gen_num);
    const auto salt = method == CipherMethod::AESV2 ? bytes("sAlT") : View{};
    auto input = concatenate({key, object, salt});
    digest = crypto::md5(input);
    crypto::secure_zero(input);
    key = View(digest).first(std::min(key.size() + 5, digest.size()));
    if (method == CipherMethod::RC4) {
      return crypto::rc4_crypt(key, data);
    }
  } else if (method != CipherMethod::AESV3) {
    return unsupported("Expected AESV3 for 256-bit PDF encryption");
  }

  // Algorithm 1.A uses the file key directly. Both AES modes prefix a
  // separate random IV to each encrypted string or stream.
  if (encrypt_rng) {
    std::array<Byte, 16> iv{};
    auto generated = encrypt_rng->fill(iv);
    if (!generated) {
      return generated.error();
    }
    auto encrypted = method == CipherMethod::AESV2 ? crypto::aes_128_cbc_encrypt(key, iv, data)
                                                   : crypto::aes_256_cbc_encrypt(key, iv, data);
    if (!encrypted) {
      return encrypted.error();
    }
    return concatenate({iv, encrypted.value()});
  }
  if (data.size() < 32 || data.size() % 16 != 0) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid encrypted AES string or stream length"};
  }
  const auto iv = data.first(16);
  const auto ciphertext = data.subspan(16);
  return method == CipherMethod::AESV2 ? crypto::aes_128_cbc_decrypt(key, iv, ciphertext)
                                       : crypto::aes_256_cbc_decrypt(key, iv, ciphertext);
}

}  // namespace vellum::doc
