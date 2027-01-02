/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "arm64_file_extension_issuer.hpp"

#include "crypto/host_entropy.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <vector>

namespace ilemu::bsd::sandbox {
namespace {

constexpr std::string_view record_prefix = "ilemu-arm64-file-v1.";
// The 11A470a sandbox_extension_issue wrapper allocates 2048 bytes.
constexpr std::size_t reply_capacity = 2048U;

template<typename T>
void append_value(std::vector<std::byte>& bytes, T value)
{
    for (std::size_t byte = 0; byte < sizeof(T); ++byte)
        bytes.push_back(static_cast<std::byte>(value >> (byte * 8U)));
}

void append_string(std::vector<std::byte>& bytes, std::string_view value)
{
    append_value(bytes, static_cast<std::uint16_t>(value.size()));
    const auto text = std::as_bytes(std::span { value.data(), value.size() });
    bytes.insert(bytes.end(), text.begin(), text.end());
}

} // namespace

std::unique_ptr<Arm64FileExtensionIssuer> Arm64FileExtensionIssuer::create()
{
    auto issuer = std::unique_ptr<Arm64FileExtensionIssuer> { new Arm64FileExtensionIssuer };
    if (!fill_host_entropy(issuer->key_))
        return { };
    return issuer;
}

Arm64FileExtensionIssuer::~Arm64FileExtensionIssuer()
{
    OPENSSL_cleanse(key_.data(), key_.size());
}

std::optional<std::string> Arm64FileExtensionIssuer::issue(
    const FileExtensionIssue& claims) const
{
    std::array<std::byte, 16> nonce;
    if (!fill_host_entropy(nonce))
        return std::nullopt;
    return seal(claims, nonce);
}

std::optional<std::string> Arm64FileExtensionIssuer::seal(
    const FileExtensionIssue& claims, std::span<const std::byte, 16> nonce) const
{
    if (claims.issuer_signing_identifier.size() > 255U ||
        claims.extension_class.size() > 255U || claims.guest_path.size() > 1023U)
        return std::nullopt;

    std::vector<std::byte> bytes { nonce.begin(), nonce.end() };
    append_value(bytes, claims.issuer_incarnation);
    for (const auto word : claims.issuer)
        append_value(bytes, word);
    append_string(bytes, claims.issuer_signing_identifier);
    append_string(bytes, claims.extension_class);
    append_string(bytes, claims.guest_path);
    append_value(bytes, claims.mount_device);
    append_value(bytes, claims.catalog_id);
    append_value(bytes, claims.permanent_id);
    append_value(bytes, claims.vnode_type);
    const auto exported_size = bytes.size();
    // Bind the resolved backing generation without exporting host metadata.
    for (const auto word : claims.host_vnode_identity)
        append_value(bytes, word);
    append_value(bytes, claims.host_change_seconds);
    append_value(bytes, claims.host_change_nanoseconds);
    std::array<unsigned char, 32> authentication;
    unsigned int authentication_size = 0;
    if (!HMAC(EVP_sha256(), key_.data(), static_cast<int>(key_.size()),
            reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(),
            authentication.data(), &authentication_size) ||
        authentication_size != authentication.size())
        return std::nullopt;

    bytes.resize(exported_size);
    const auto tag = std::as_bytes(std::span { authentication });
    bytes.insert(bytes.end(), tag.begin(), tag.end());
    const auto encoded_size = 4U * ((bytes.size() + 2U) / 3U);
    if (record_prefix.size() + encoded_size >= reply_capacity)
        return std::nullopt;
    std::string record { record_prefix };
    record.resize(record_prefix.size() + encoded_size + 1U);
    const auto length = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(record.data() + record_prefix.size()),
        reinterpret_cast<const unsigned char*>(bytes.data()),
        static_cast<int>(bytes.size()));
    if (length < 0 || static_cast<std::size_t>(length) != encoded_size)
        return std::nullopt;
    record.pop_back();
    return record;
}

bool Arm64FileExtensionIssuer::matches(std::string_view record,
    const FileExtensionIssue& claims) const
{
    if (!record.starts_with(record_prefix) || record.size() >= reply_capacity)
        return false;
    const auto encoded = record.substr(record_prefix.size());
    constexpr auto nonce_base64_prefix = 24U;
    if (encoded.size() < nonce_base64_prefix)
        return false;
    std::array<unsigned char, 18> decoded;
    if (EVP_DecodeBlock(decoded.data(),
            reinterpret_cast<const unsigned char*>(encoded.data()), nonce_base64_prefix) !=
        static_cast<int>(decoded.size()))
        return false;
    const auto nonce = std::as_bytes(std::span { decoded }).first<16>();
    const auto expected = seal(claims, nonce);
    return expected && expected->size() == record.size() &&
        CRYPTO_memcmp(expected->data(), record.data(), record.size()) == 0;
}

} // namespace ilemu::bsd::sandbox
