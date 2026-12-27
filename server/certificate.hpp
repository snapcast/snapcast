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

#pragma once

#if defined(HAS_OPENSSL) && !defined(WINDOWS)

// standard headers
#include <filesystem>
#include <string>
#include <vector>


/// Creates and renews a self signed server certificate
namespace certificate
{

/// Certificate and private key file (PEM format)
struct Files
{
    std::filesystem::path certificate; ///< certificate file
    std::filesystem::path key;         ///< private key file
};

/// @return names and IP addresses of this host
std::vector<std::string> getLocalNames();

/// Create a self signed certificate for @p names (host names and IP addresses) in @p directory.
/// Existing files are kept, unless they are unusable or the certificate is about to expire.
/// @return the certificate and key file
/// @throw SnapException on failure
Files createSelfSigned(const std::filesystem::path& directory, const std::vector<std::string>& names);

/// @return the SHA-256 fingerprint of the certificate in @p filename
std::string getFingerprint(const std::filesystem::path& filename);

} // namespace certificate

#endif
