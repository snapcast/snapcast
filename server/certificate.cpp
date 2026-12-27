/***
    This file is part of snapcast
    Copyright (C) 2014-2026  Johannes Pohl

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
***/

#if defined(HAS_OPENSSL) && !defined(WINDOWS)

// prototype/interface header file
#include "certificate.hpp"

// local headers
#include "common/aixlog.hpp"
#include "common/snap_exception.hpp"

// 3rd party headers
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>

// standard headers
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <ifaddrs.h>
#include <memory>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>


namespace fs = std::filesystem;

namespace certificate
{

static constexpr auto LOG_TAG = "Certificate";

namespace
{

/// Some systems don't accept certificates that are valid for a longer time
constexpr int VALID_DAYS = 825;
/// Renew the certificate if it expires in less than this
constexpr int RENEW_DAYS = 30;
constexpr long SECONDS_PER_DAY = 24 * 60 * 60;

template <typename T, void (*free_function)(T*)>
struct Deleter
{
    void operator()(T* ptr) const
    {
        free_function(ptr);
    }
};

using X509Ptr = std::unique_ptr<X509, Deleter<X509, X509_free>>;
using KeyPtr = std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY, EVP_PKEY_free>>;
using KeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, Deleter<EVP_PKEY_CTX, EVP_PKEY_CTX_free>>;
using ExtensionPtr = std::unique_ptr<X509_EXTENSION, Deleter<X509_EXTENSION, X509_EXTENSION_free>>;
using NamePtr = std::unique_ptr<X509_NAME, Deleter<X509_NAME, X509_NAME_free>>;
using BioPtr = std::unique_ptr<BIO, Deleter<BIO, BIO_free_all>>;

/// Throw if an OpenSSL call failed
void check(bool success, const std::string& what)
{
    if (success)
        return;
    std::array<char, 256> message{};
    ERR_error_string_n(ERR_get_error(), message.data(), message.size());
    ERR_clear_error();
    throw SnapException("Failed to create certificate: " + what + ": " + message.data());
}

X509Ptr readCertificate(const fs::path& filename)
{
    BioPtr bio(BIO_new_file(filename.c_str(), "r"));
    X509Ptr cert(bio ? PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr) : nullptr);
    ERR_clear_error();
    return cert;
}

KeyPtr readKey(const fs::path& filename)
{
    BioPtr bio(BIO_new_file(filename.c_str(), "r"));
    // The callback prevents OpenSSL from asking for a password on the terminal
    auto no_password = [](char* /*buf*/, int /*size*/, int /*rwflag*/, void* /*userdata*/) { return -1; };
    KeyPtr key(bio ? PEM_read_bio_PrivateKey(bio.get(), nullptr, no_password, nullptr) : nullptr);
    ERR_clear_error();
    return key;
}

/// @return if the files exist, match and the certificate is still valid for some time
bool isUsable(const Files& files)
{
    auto cert = readCertificate(files.certificate);
    auto key = readKey(files.key);
    if (!cert || !key)
        return false;
    const bool matches = (X509_check_private_key(cert.get(), key.get()) == 1);
    ERR_clear_error();
    time_t renew_time = time(nullptr) + RENEW_DAYS * SECONDS_PER_DAY;
    return matches && (X509_cmp_time(X509_get0_notAfter(cert.get()), &renew_time) > 0);
}

void addExtension(X509* cert, int nid, const std::string& value)
{
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, cert, cert, nullptr, nullptr, 0);
    ExtensionPtr extension(X509V3_EXT_conf_nid(nullptr, &ctx, nid, value.c_str()));
    check(extension != nullptr, "extension '" + value + "'");
    check(X509_add_ext(cert, extension.get(), -1) == 1, "add extension '" + value + "'");
}

/// @return the "Subject Alternative Name" for @p names, invalid names are ignored
std::string getAltNames(const std::vector<std::string>& names)
{
    std::vector<std::string> entries;
    for (const auto& name : names)
    {
        boost::system::error_code ec;
        const auto address = boost::asio::ip::make_address(name, ec);
        std::string entry;
        if (!ec)
            entry = "IP:" + address.to_string();
        else if (!name.empty() && (name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._*") == std::string::npos))
            entry = "DNS:" + name;
        else
        {
            LOG(WARNING, LOG_TAG) << "Ignoring invalid name: '" << name << "'\n";
            continue;
        }
        if (std::find(entries.begin(), entries.end(), entry) == entries.end())
            entries.push_back(entry);
    }
    if (entries.empty())
        throw SnapException("Failed to create certificate: no valid host name");

    std::string result;
    for (const auto& entry : entries)
        result += (result.empty() ? "" : ",") + entry;
    return result;
}

/// Write @p bio to @p filename, the file is created with permissions @p mode
void writeFile(const fs::path& filename, BIO* bio, mode_t mode)
{
    const fs::path tmp_filename = filename.native() + ".tmp";
    ::unlink(tmp_filename.c_str());
    const int fd = ::open(tmp_filename.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd == -1)
        throw SnapException("Failed to create '" + tmp_filename.native() + "': " + std::strerror(errno));

    char* data = nullptr;
    const auto size = static_cast<size_t>(BIO_get_mem_data(bio, &data));
    bool success = (::write(fd, data, size) == static_cast<ssize_t>(size)) && (::fsync(fd) == 0);
    success = (::close(fd) == 0) && success;
    if (!success || (std::rename(tmp_filename.c_str(), filename.c_str()) != 0))
    {
        const std::string error = std::strerror(errno);
        ::unlink(tmp_filename.c_str());
        throw SnapException("Failed to write '" + filename.native() + "': " + error);
    }
}

} // namespace


std::vector<std::string> getLocalNames()
{
    std::vector<std::string> names;
    boost::system::error_code ec;
    const std::string host = boost::asio::ip::host_name(ec);
    if (!ec && !host.empty())
    {
        names.push_back(host);
        // mDNS name
        if (host.find('.') == std::string::npos)
            names.push_back(host + ".local");
    }
    names.insert(names.end(), {"localhost", "127.0.0.1", "::1"});

    ifaddrs* interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0)
        return names;
    for (const auto* interface = interfaces; interface != nullptr; interface = interface->ifa_next)
    {
        if (interface->ifa_addr == nullptr)
            continue;
        if (interface->ifa_addr->sa_family == AF_INET)
        {
            sockaddr_in addr{};
            std::memcpy(&addr, interface->ifa_addr, sizeof(addr));
            names.push_back(boost::asio::ip::address_v4(ntohl(addr.sin_addr.s_addr)).to_string());
        }
        else if (interface->ifa_addr->sa_family == AF_INET6)
        {
            sockaddr_in6 addr{};
            std::memcpy(&addr, interface->ifa_addr, sizeof(addr));
            boost::asio::ip::address_v6::bytes_type bytes;
            std::memcpy(bytes.data(), &addr.sin6_addr, bytes.size());
            const boost::asio::ip::address_v6 address(bytes);
            // Link local addresses are only usable with a scope id, which is not supported by certificates
            if (!address.is_link_local())
                names.push_back(address.to_string());
        }
    }
    freeifaddrs(interfaces);
    return names;
}


Files createSelfSigned(const fs::path& directory, const std::vector<std::string>& names)
{
    Files files{directory / "snapserver.crt", directory / "snapserver.key"};
    if (isUsable(files))
        return files;

    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec)
        throw SnapException("Failed to create directory '" + directory.native() + "': " + ec.message());

    EVP_PKEY* raw_key = nullptr;
    KeyCtxPtr ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr));
    check(ctx && (EVP_PKEY_keygen_init(ctx.get()) == 1) && (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), NID_X9_62_prime256v1) == 1) &&
              (EVP_PKEY_CTX_set_ec_param_enc(ctx.get(), OPENSSL_EC_NAMED_CURVE) == 1) && (EVP_PKEY_keygen(ctx.get(), &raw_key) == 1),
          "private key");
    const KeyPtr key(raw_key);

    const X509Ptr cert(X509_new());
    check(cert && (X509_set_version(cert.get(), 2) == 1), "X509");

    // Positive random serial number
    std::array<unsigned char, 16> serial{};
    check(RAND_bytes(serial.data(), static_cast<int>(serial.size())) == 1, "serial number");
    serial[0] = (serial[0] & 0x7f) | 0x40;
    BIGNUM* number = BN_bin2bn(serial.data(), static_cast<int>(serial.size()), nullptr);
    const bool has_serial = (number != nullptr) && (BN_to_ASN1_INTEGER(number, X509_get_serialNumber(cert.get())) != nullptr);
    BN_free(number);
    check(has_serial, "serial number");

    // Start one day in the past, the clocks of the clients might differ
    check((X509_gmtime_adj(X509_getm_notBefore(cert.get()), -SECONDS_PER_DAY) != nullptr) &&
              (X509_time_adj_ex(X509_getm_notAfter(cert.get()), VALID_DAYS - 1, 0, nullptr) != nullptr),
          "validity");
    check(X509_set_pubkey(cert.get(), key.get()) == 1, "public key");

    const NamePtr subject(X509_NAME_new());
    const std::string common_name = "Snapserver";
    check(subject &&
              (X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char*>(common_name.c_str()), -1, -1, 0) == 1) &&
              (X509_set_subject_name(cert.get(), subject.get()) == 1) && (X509_set_issuer_name(cert.get(), subject.get()) == 1),
          "subject");

    // Not a CA: if the certificate is installed on a device, it can't be used to sign certificates for other sites
    addExtension(cert.get(), NID_basic_constraints, "critical,CA:FALSE");
    // No "key usage": without "keyCertSign", OpenSSL 1.1 doesn't accept a self signed certificate as trusted
    addExtension(cert.get(), NID_ext_key_usage, "serverAuth");
    addExtension(cert.get(), NID_subject_key_identifier, "hash");
    addExtension(cert.get(), NID_subject_alt_name, getAltNames(names));
    check(X509_sign(cert.get(), key.get(), EVP_sha256()) > 0, "signature");

    const BioPtr key_bio(BIO_new(BIO_s_mem()));
    check(key_bio && (PEM_write_bio_PrivateKey(key_bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1), "write private key");
    const BioPtr cert_bio(BIO_new(BIO_s_mem()));
    check(cert_bio && (PEM_write_bio_X509(cert_bio.get(), cert.get()) == 1), "write certificate");

    writeFile(files.key, key_bio.get(), S_IRUSR | S_IWUSR);
    writeFile(files.certificate, cert_bio.get(), S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
    LOG(NOTICE, LOG_TAG) << "Created self signed certificate: " << files.certificate.native() << "\n";
    return files;
}


std::string getFingerprint(const fs::path& filename)
{
    auto cert = readCertificate(filename);
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    check(cert && (X509_digest(cert.get(), EVP_sha256(), digest.data(), &size) == 1), "fingerprint of '" + filename.native() + "'");
    std::string result;
    for (unsigned int n = 0; n < size; ++n)
    {
        std::array<char, 4> hex{};
        std::snprintf(hex.data(), hex.size(), "%s%02X", (n == 0) ? "" : ":", digest[n]);
        result += hex.data();
    }
    return result;
}

} // namespace certificate

#endif
