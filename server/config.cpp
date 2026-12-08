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

// prototype/interface header file
#include "config.hpp"

// local headers
#include "common/aixlog.hpp"
#include "common/snap_exception.hpp"
#include "common/str_compat.hpp"
#include "common/utils/file_utils.hpp"

// standard headers
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <sys/types.h>

using namespace std;



Config::~Config()
{
    save();
}


void Config::init(const std::string& root_directory, const std::string& user, const std::string& group)
{
    string dir;
    auto home = getenv("HOME");
    if (!root_directory.empty())
        dir = root_directory;
    else if (home == nullptr)
        dir = "/var/lib/snapserver/";
    else
        dir = string{home} + "/.config/snapserver/";

    if (!dir.empty() && (dir.back() != '/'))
        dir += "/";

    // if (dir.find("/var/lib/snapserver") == string::npos)
    //     dir += ".config/snapserver/";

    int status = utils::file::mkdirRecursive(dir.c_str(), S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH);
    if ((status != 0) && (errno != EEXIST))
        throw SnapException("failed to create persistent settings directory: \"" + dir + "\": " + cpt::to_string(errno));

    filename_ = dir + "server.json";
    activity_filename_ = dir + "activity.json";
    LOG(DEBUG) << "Internal persistent settings file: \"" << filename_ << "\"\n";

    int fd;
    if ((fd = open(filename_.c_str(), O_RDWR | O_CREAT, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)) == -1)
    {
        if (errno == EACCES)
            throw std::runtime_error("failed to open file \"" + filename_ + "\", permission denied (error " + cpt::to_string(errno) + ")");
        else
            throw std::runtime_error("failed to open file \"" + filename_ + "\", error " + cpt::to_string(errno));
    }
    close(fd);

    if (!user.empty() && !group.empty())
    {
        try
        {
            utils::file::do_chown(dir, user, group);
            utils::file::do_chown(filename_, user, group);
        }
        catch (const std::exception& e)
        {
            LOG(ERROR) << "Exception in chown: " << e.what() << "\n";
        }
    }

    try
    {
        ifstream ifs(filename_, std::ifstream::in);
        if (ifs.good() && (ifs.peek() != std::ifstream::traits_type::eof()))
        {
            json j;
            ifs >> j;
            if (j.count("ConfigVersion") != 0u)
            {
                json jGroups = j["Groups"];
                for (const auto& jGroup : jGroups)
                {
                    GroupPtr group = make_shared<Group>();
                    group->fromJson(jGroup);
                    // if (client->id.empty() || getClientInfo(client->id))
                    //     continue;
                    groups.push_back(group);
                }
            }
        }
    }
    catch (const std::exception& e)
    {
        LOG(ERROR) << "Error reading config: " << e.what() << "\n";
    }
    loadActivityLog();
}


void Config::save()
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (filename_.empty())
        init();
    std::ofstream ofs(filename_.c_str(), std::ofstream::out | std::ofstream::trunc);
    json clients = {{"ConfigVersion", 2}, {"Groups", getGroupsJson()}};
    // ofs << std::setw(4) << clients;
    ofs << clients;
    ofs.close();
    saveActivityLog();
}


bool Config::recordActivity(const std::string& method, const char* target_type, const std::string& target_id, json before, json after, json actor)
{
    if (before == after)
        return false;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    activity_.push_back({{"id", activity_id_ + 1},
                         {"timestamp_ms", timestamp_ms},
                         {"method", method},
                         {"target_type", target_type},
                         {"target_id", target_id},
                         {"before", std::move(before)},
                         {"after", std::move(after)},
                         {"actor", std::move(actor)}});
    ++activity_id_;
    if (activity_.size() > activity_limit)
        activity_.pop_front();
    activity_dirty_ = true;
    return true;
}


json Config::getActivityLog(uint64_t after_id, std::size_t limit) const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    json events = json::array();
    bool has_more = false;
    for (const auto& event : activity_)
    {
        if (event["id"].get<uint64_t>() <= after_id)
            continue;
        if (events.size() == limit)
        {
            has_more = true;
            break;
        }
        events.push_back(event);
    }
    return {{"events", std::move(events)},
            {"has_more", has_more},
            {"oldest_id", activity_.empty() ? json(nullptr) : activity_.front()["id"]},
            {"latest_id", activity_.empty() ? json(nullptr) : activity_.back()["id"]}};
}


void Config::loadActivityLog()
{
    std::ifstream file(activity_filename_);
    if (!file)
        return;

    try
    {
        json events;
        file >> events;
        if (!events.is_array())
            throw std::runtime_error("expected an array of activity events");

        std::deque<json> activity;
        uint64_t last_id = 0;
        for (auto& event : events)
        {
            const auto& id = event.at("id");
            if (!id.is_number_unsigned() || id.get<uint64_t>() <= last_id)
                throw std::runtime_error("invalid activity event ID");
            last_id = id.get<uint64_t>();
            activity.push_back(std::move(event));
            if (activity.size() > activity_limit)
                activity.pop_front();
        }
        activity_ = std::move(activity);
        activity_id_ = last_id;
    }
    catch (const std::exception& e)
    {
        LOG(ERROR) << "Error reading activity log: " << e.what() << "\n";
    }
}


void Config::saveActivityLog()
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!activity_dirty_)
        return;

    // Write to a private file, then atomically replace the previous snapshot.
    const auto contents = json(activity_).dump();
    std::string temporary = activity_filename_ + ".XXXXXX";
    const int fd = mkstemp(temporary.data());
    if (fd == -1)
    {
        LOG(ERROR) << "Could not create temporary activity log (error " << errno << ")\n";
        return;
    }

    bool written = false;
    if (FILE* file = fdopen(fd, "w"))
    {
        written = std::fwrite(contents.data(), 1, contents.size(), file) == contents.size();
        written = std::fclose(file) == 0 && written;
    }
    else
        close(fd);

    if (written && std::rename(temporary.c_str(), activity_filename_.c_str()) == 0)
        activity_dirty_ = false;
    else
    {
        LOG(ERROR) << "Could not save the activity log (error " << errno << ")\n";
        std::remove(temporary.c_str());
    }
}


ClientInfoPtr Config::getClientInfo(const std::string& client_id) const
{
    if (client_id.empty())
        return nullptr;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const auto& group : groups)
    {
        for (auto client : group->clients)
        {
            if (client->id == client_id)
                return client;
        }
    }

    return nullptr;
}


GroupPtr Config::addClientInfo(const ClientInfoPtr& client)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    GroupPtr group = getGroupFromClient(client);
    if (!group)
    {
        group = std::make_shared<Group>();
        group->addClient(client);
        groups.push_back(group);
    }
    return group;
}


GroupPtr Config::addClientInfo(const std::string& client_id)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    ClientInfoPtr client = getClientInfo(client_id);
    if (!client)
        client = make_shared<ClientInfo>(client_id);
    return addClientInfo(client);
}


GroupPtr Config::getGroup(const std::string& group_id) const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const auto& group : groups)
    {
        if (group->id == group_id)
            return group;
    }

    return nullptr;
}


GroupPtr Config::getGroupFromClient(const std::string& client_id)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const auto& group : groups)
    {
        for (const auto& c : group->clients)
        {
            if (c->id == client_id)
                return group;
        }
    }
    return nullptr;
}


GroupPtr Config::getGroupFromClient(const ClientInfoPtr& client)
{
    return getGroupFromClient(client->id);
}


json Config::getServerStatus(const json& streams) const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    Host host;
    host.update();
    // TODO: Set MAC and IP
    Snapserver snapserver("Snapserver", VERSION);
    json serverStatus = {{"server",
                          {{"host", host.toJson()}, // getHostName()},
                           {"snapserver", snapserver.toJson()}}},
                         {"groups", getGroupsJson()},
                         {"streams", streams}};

    return serverStatus;
}


std::vector<GroupPtr> Config::getGroups() const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return groups;
}


json Config::getGroupsJson() const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    json result = json::array();
    for (const auto& group : groups)
        result.push_back(group->toJson());
    return result;
}


void Config::remove(const ClientInfoPtr& client)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto group = getGroupFromClient(client);
    if (!group)
        return;
    group->removeClient(client);
    if (group->empty())
        remove(group);
}


void Config::remove(const GroupPtr& group, bool force)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!group)
        return;

    if (group->empty() || force)
        groups.erase(std::remove(groups.begin(), groups.end(), group), groups.end());
}


std::mutex& Config::getMutex()
{
    return client_mutex_;
}

/*
GroupPtr Config::removeFromGroup(const std::string& groupId, const std::string& clientId)
{
        GroupPtr group = getGroup(groupId);
        if (!group || (group->id != groupId))
                return group;

        auto client = getClientInfo(clientId);
        if (client)
                group->clients.erase(std::remove(group->clients.begin(), group->clients.end(), client), group->clients.end());

        addClientInfo(clientId);
        return group;
}


GroupPtr Config::setGroupForClient(const std::string& groupId, const std::string& clientId)
{
        GroupPtr oldGroup = getGroupFromClient(clientId);
        if (oldGroup && (oldGroup->id == groupId))
                return oldGroup;

        GroupPtr newGroup = getGroup(groupId);
        if (!newGroup)
                return nullptr;

        auto client = getClientInfo(clientId);
        if (!client)
                return nullptr;

        if (oldGroup)
                removeFromGroup(oldGroup->id, clientId);

        newGroup->addClient(client);
        return newGroup;
}
*/
