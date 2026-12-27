/***
    This file is part of snapcast
    Copyright (C) 2014-2025  Johannes Pohl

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

// prototype/interface header file
#include "file_utils.hpp"

// local headers
#include "common/aixlog.hpp"

// local headers
#include "string_utils.hpp"

// 3rd party headers

// standard headers
#ifndef WINDOWS
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <vector>
#endif
#include <filesystem>


namespace utils::file
{

static constexpr auto LOG_TAG = "FileUtils";


bool exists(const std::string& filename)
{
    return std::filesystem::exists(filename);
}


#ifndef WINDOWS
std::optional<std::filesystem::path> isInDirectory(std::filesystem::path filename, std::filesystem::path directory)
{
    auto addLeadingSlash = [](const std::filesystem::path& path) -> std::filesystem::path
    { return path.native() + std::filesystem::path::preferred_separator; };
    // convert directory to normalized absolute path with trailing slash
    directory = addLeadingSlash(std::filesystem::weakly_canonical(directory));
    // if exe file name is relative, prepend the sandbox_dir
    if (!filename.is_absolute())
        filename = directory / filename;
    // convert filename to normalized absolute path
    filename = std::filesystem::weakly_canonical(filename);
    // check if file is located in directory
    bool res = (addLeadingSlash(filename.parent_path()).native().find(directory.native()) == 0);
    LOG(DEBUG, LOG_TAG) << "isInDirectory: '" << addLeadingSlash(filename.parent_path()).native() << "', directory: '" << directory.native()
                        << "', res: " << res << "\n";
    LOG(DEBUG, LOG_TAG) << "isInDirectory: '" << filename << "', directory: '" << directory << "', res: " << res << "\n";
    if (res)
        return filename;
    return std::nullopt;
}


void do_chown(const std::string& file_path, const std::string& user_name, const std::string& group_name)
{
    if (user_name.empty() && group_name.empty())
        return;

    if (!utils::file::exists(file_path))
        return;

    uid_t uid = -1;
    gid_t gid = -1;

    if (!user_name.empty())
    {
        const struct passwd* pwd = getpwnam(user_name.c_str());
        if (pwd == nullptr)
            throw std::runtime_error("Failed to get uid");
        uid = pwd->pw_uid;
    }

    if (!group_name.empty())
    {
        const struct group* grp = getgrnam(group_name.c_str());
        if (grp == nullptr)
            throw std::runtime_error("Failed to get gid");
        gid = grp->gr_gid;
    }

    if (chown(file_path.c_str(), uid, gid) == -1)
        throw std::runtime_error("chown failed");
}


int mkdirRecursive(const char* path, mode_t mode)
{
    std::vector<std::string> pathes = utils::string::split(path, '/');
    std::stringstream ss;
    int res = 0;
    for (const auto& p : pathes)
    {
        if (p.empty())
            continue;
        ss << "/" << p;
        res = mkdir(ss.str().c_str(), mode);
        if ((res != 0) && (errno != EEXIST))
            return res;
    }
    return res;
}


namespace
{

/// @throw std::system_error (a std::runtime_error) with the errno value @p error
[[noreturn]] void throwError(int error, const std::string& what)
{
    throw std::system_error(error, std::generic_category(), what);
}


/// Write @p content to the open file @p fd, flush it to disk and close @p fd (also in case of an error)
void writeSyncClose(int fd, const std::string& content, const std::string& filename)
{
    try
    {
        size_t written = 0;
        while (written < content.size())
        {
            ssize_t res = ::write(fd, content.data() + written, content.size() - written);
            if (res >= 0)
                written += static_cast<size_t>(res);
            else if (errno != EINTR)
                throwError(errno, "failed to write '" + filename + "'");
        }
        if (::fsync(fd) != 0)
            throwError(errno, "failed to sync '" + filename + "'");
    }
    catch (...)
    {
        ::close(fd);
        throw;
    }

    if (::close(fd) != 0)
        throwError(errno, "failed to close '" + filename + "'");
}


void overwriteFile(const std::string& filename, const std::string& content)
{
    int fd = ::open(filename.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
    if (fd == -1)
        throwError(errno, "failed to open '" + filename + "'");
    writeSyncClose(fd, content, filename);
}

} // namespace


void writeFileAtomic(const std::string& filename, const std::string& content)
{
    // Resolve symlinks, to replace the link's target and not the link
    const std::filesystem::path path = std::filesystem::weakly_canonical(filename);
    const std::string tmp_filename = path.native() + ".tmp";

    int fd = ::open(tmp_filename.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
    if (fd == -1)
    {
        const int error = errno;
        // Only overwrite in place if a temporary file is not possible at all. In case of e.g. a full disk, truncating the file would lose its content
        if ((error != EACCES) && (error != EPERM) && (error != EROFS) && (error != EISDIR))
            throwError(error, "failed to create '" + tmp_filename + "'");
        LOG(DEBUG, LOG_TAG) << "Failed to create '" << tmp_filename << "', error: " << error << ", overwriting '" << path.native() << "'\n";
        overwriteFile(path.native(), content);
        return;
    }

    // Keep owner and permissions of the existing file
    struct stat st = {};
    if (::stat(path.c_str(), &st) == 0)
    {
        if (::fchown(fd, st.st_uid, st.st_gid) != 0)
            LOG(DEBUG, LOG_TAG) << "Failed to set owner of '" << tmp_filename << "'\n";
        if (::fchmod(fd, st.st_mode & 07777) != 0)
            LOG(DEBUG, LOG_TAG) << "Failed to set permissions of '" << tmp_filename << "'\n";
    }

    try
    {
        writeSyncClose(fd, content, tmp_filename);
    }
    catch (...)
    {
        // The original file is still intact
        ::unlink(tmp_filename.c_str());
        throw;
    }

    if (std::rename(tmp_filename.c_str(), path.c_str()) != 0)
    {
        const int error = errno;
        ::unlink(tmp_filename.c_str());
        // EBUSY: the file is a mount point, e.g. bind mounted into a container
        if ((error != EBUSY) && (error != EXDEV) && (error != EACCES) && (error != EPERM))
            throwError(error, "failed to rename '" + tmp_filename + "'");
        LOG(DEBUG, LOG_TAG) << "Failed to rename '" << tmp_filename << "', error: " << error << ", overwriting '" << path.native() << "'\n";
        overwriteFile(path.native(), content);
        return;
    }

    // Flush the directory entry. Not supported by all filesystems, so errors are ignored
    int dir_fd = ::open(path.parent_path().c_str(), O_RDONLY | O_CLOEXEC);
    if (dir_fd != -1)
    {
        ::fsync(dir_fd);
        ::close(dir_fd);
    }
}
#endif

} // namespace utils::file
