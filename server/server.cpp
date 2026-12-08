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
#include "server.hpp"

// local headers
#include "common/aixlog.hpp"
#include "common/message/client_info.hpp"
#include "common/message/error.hpp"
#include "common/message/hello.hpp"
#include "common/message/server_settings.hpp"
#include "common/message/time.hpp"
#include "config.hpp"
#include "jsonrpcpp.hpp"

// 3rd party headers

// standard headers
#include <algorithm>
#include <chrono>
#include <iostream>
#include <memory>


using namespace std;
using namespace streamreader;

using json = nlohmann::json;

static constexpr auto LOG_TAG = "Server";

namespace
{
json activityActor(const std::string& ip, const char* transport, const AuthInfo& auth, bool authentication_enabled)
{
    boost::system::error_code ec;
    auto address = boost::asio::ip::make_address(ip, ec);
    if (!ec && address.is_v6() && address.to_v6().is_v4_mapped())
        address = boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, address.to_v6());
    json actor = {{"ip", ec || address.is_unspecified() ? json(nullptr) : json(address.to_string())}, {"transport", transport}};
    if (authentication_enabled && auth.isAuthenticated() && !auth.username().empty())
        actor["username"] = auth.username();
    return actor;
}

std::string activityControllerName(const jsonrpcpp::Request& request)
{
    const auto& params = request.params();
    if (!params.has("controller_name"))
        return {};

    const auto value = params.get("controller_name");
    if (!value.is_string())
        throw jsonrpcpp::InvalidParamsException("controller_name must be a string", request.id());

    const auto& name = value.get_ref<const std::string&>();
    const auto first = name.find_first_not_of(' ');
    if (first == std::string::npos)
        throw jsonrpcpp::InvalidParamsException("controller_name must not be empty", request.id());

    auto trimmed = name.substr(first, name.find_last_not_of(' ') - first + 1);
    if (trimmed.size() > 128 || std::any_of(trimmed.begin(), trimmed.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }))
        throw jsonrpcpp::InvalidParamsException("controller_name must be at most 128 bytes and contain no ASCII control characters", request.id());
    return trimmed;
}

std::optional<json> activityValue(const std::string& method, const std::string& id)
{
    auto& config = Config::instance();
    if (method == "Client.SetVolume" || method == "Client.SetLatency" || method == "Client.SetName")
    {
        const auto client = config.getClientInfo(id);
        if (!client)
            return std::nullopt;
        if (method == "Client.SetVolume")
            return client->config.volume.toJson();
        if (method == "Client.SetLatency")
            return client->config.latency;
        return client->config.name;
    }
    if (method == "Group.SetMute" || method == "Group.SetStream" || method == "Group.SetName" || method == "Group.SetClients")
    {
        const auto group = config.getGroup(id);
        if (method == "Group.SetClients")
        {
            json members = json::array();
            if (group)
            {
                for (const auto& client : group->clients)
                    members.push_back(client->id);
            }
            return members;
        }
        if (!group)
            return std::nullopt;
        if (method == "Group.SetMute")
            return group->muted;
        if (method == "Group.SetStream")
            return group->streamId;
        return group->name;
    }
    if (method == "Server.DeleteClient")
    {
        const auto group = config.getGroupFromClient(id);
        return group ? json(group->id) : json(nullptr);
    }
    return std::nullopt;
}
} // namespace



Server::Server(boost::asio::io_context& io_context, ServerSettings serverSettings)
    : io_context_(io_context), config_timer_(io_context), activity_timer_(io_context, std::chrono::steady_clock::time_point::min()),
      settings_(std::move(serverSettings)), request_factory_(*this)
{
}


void Server::onNewSession(std::shared_ptr<StreamSession> session)
{
    LOG(DEBUG, LOG_TAG) << "onNewSession\n";
    streamServer_->addSession(session);
}


void Server::onPropertiesChanged(const PcmStream* pcmStream, const Properties& properties)
{
    LOG(DEBUG, LOG_TAG) << "Properties changed, stream: " << pcmStream->getName() << ", properties: " << properties.toJson().dump(3) << "\n";

    // Send properties to all connected control clients
    json notification =
        jsonrpcpp::Notification("Stream.OnProperties", jsonrpcpp::Parameter("id", pcmStream->getId(), "properties", properties.toJson())).to_json();
    controlServer_->send(notification.dump(), nullptr);
}


void Server::onStateChanged(const PcmStream* pcmStream, ReaderState state)
{
    // clang-format off
    // Notification: {"jsonrpc":"2.0","method":"Stream.OnUpdate","params":{"id":"stream 1","stream":{"id":"stream 1","status":"idle","uri":{"fragment":"","host":"","path":"/tmp/snapfifo","query":{"chunk_ms":"20","codec":"flac","name":"stream 1","sampleformat":"48000:16:2"},"raw":"pipe:///tmp/snapfifo?name=stream 1","scheme":"pipe"}}}}
    // clang-format on
    LOG(INFO, LOG_TAG) << "onStateChanged (" << pcmStream->getName() << "): " << state << "\n";
    //	LOG(INFO, LOG_TAG) << pcmStream->toJson().dump(4);
    json notification = jsonrpcpp::Notification("Stream.OnUpdate", jsonrpcpp::Parameter("id", pcmStream->getId(), "stream", pcmStream->toJson())).to_json();
    controlServer_->send(notification.dump(), nullptr);
    // cout << "Notification: " << notification.dump() << "\n";
}


void Server::onChunkRead(const PcmStream* pcmStream, const msg::PcmChunk& chunk)
{
    std::ignore = pcmStream;
    std::ignore = chunk;
}


void Server::onChunkEncoded(const PcmStream* pcmStream, std::shared_ptr<msg::PcmChunk> chunk, double duration)
{
    streamServer_->onChunkEncoded(pcmStream, pcmStream == streamManager_->getDefaultStream().get(), chunk, duration);
}


void Server::onResync(const PcmStream* pcmStream, double ms)
{
    LOG(INFO, LOG_TAG) << "onResync (" << pcmStream->getName() << "): " << ms << " ms\n";
}


void Server::onDisconnect(StreamSession* streamSession)
{
    // notify controllers if not yet done
    ClientInfoPtr clientInfo = Config::instance().getClientInfo(streamSession->clientId);
    if (!clientInfo || !clientInfo->connected)
        return;

    clientInfo->connected = false;
    chronos::systemtimeofday(&clientInfo->lastSeen);
    saveConfig();
    if (controlServer_ != nullptr)
    {
        // Check if there is no session of this client left
        // Can happen in case of ungraceful disconnect/reconnect or
        // in case of a duplicate client id
        if (streamServer_->getStreamSession(clientInfo->id) == nullptr)
        {
            // clang-format off
            // Notification:
            // {"jsonrpc":"2.0","method":"Client.OnDisconnect","params":{"client":{"config":{"instance":1,"latency":0,"name":"","volume":{"muted":false,"percent":81}},"connected":false,"host":{"arch":"x86_64","ip":"192.168.0.54","mac":"00:21:6a:7d:74:fc","name":"T400","os":"Linux Mint 17.3 Rosa"},"id":"00:21:6a:7d:74:fc","lastSeen":{"sec":1488025523,"usec":814067},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.10.0"}},"id":"00:21:6a:7d:74:fc"}}
            // clang-format on
            json notification =
                jsonrpcpp::Notification("Client.OnDisconnect", jsonrpcpp::Parameter("id", clientInfo->id, "client", clientInfo->toJson())).to_json();
            controlServer_->send(notification.dump());
            // cout << "Notification: " << notification.dump() << "\n";
        }
    }
}


void Server::processRequest(const jsonrpcpp::request_ptr& request, ControlSession& session, const Request::OnResponse& on_response)
{
    auto& authinfo = session.authinfo;
    auto req = request_factory_.getRequest(request->method());
    if (req)
    {
        try
        {
            if (req->hasPermission(authinfo))
            {
                const auto id = request->params().has("id") ? request->params().get("id") : json(nullptr);
                auto before = id.is_string() ? activityValue(request->method(), id.get_ref<const std::string&>()) : std::nullopt;
                if (!before)
                {
                    req->execute(request, authinfo, on_response);
                    return;
                }

                auto actor = activityActor(session.peerIp(), session.transport(), authinfo, settings_.auth.enabled);
                if (!session.userAgent().empty())
                    actor["user_agent"] = session.userAgent();
                auto controller_name = activityControllerName(*request);
                if (!controller_name.empty())
                    actor["controller_name"] = std::move(controller_name);
                req->execute(request, authinfo,
                             [this, request, id = id.get<std::string>(), before = std::move(*before), actor = std::move(actor),
                              on_response](jsonrpcpp::entity_ptr response, jsonrpcpp::notification_ptr notification)
                {
                    if (response && response->is_response() && !std::static_pointer_cast<jsonrpcpp::Response>(response)->error())
                    {
                        const auto& method = request->method();
                        auto after = activityValue(method, id);
                        if (after)
                        {
                            const char* target_type = method.compare(0, 6, "Group.") == 0 ? "group" : "client";
                            if (Config::instance().recordActivity(method, target_type, id, before, std::move(*after), actor))
                                scheduleActivitySave();
                        }
                    }
                    on_response(std::move(response), std::move(notification));
                });
            }
            else
            {
                std::optional<jsonrpcpp::RequestException> e;
                if (!authinfo.isAuthenticated())
                    e.emplace(jsonrpcpp::Error("Unauthorized", 401), request->id());
                else
                    e.emplace(jsonrpcpp::Error("Forbidden", 403), request->id());
                auto response = std::make_shared<jsonrpcpp::RequestException>(e.value());
                on_response(std::move(response), nullptr);
            }
        }
        catch (const jsonrpcpp::RequestException& e)
        {
            LOG(ERROR, LOG_TAG) << "Server::onMessageReceived JsonRequestException: " << e.to_json().dump() << ", message: " << request->to_json().dump()
                                << "\n";
            auto response = std::make_shared<jsonrpcpp::RequestException>(e);
            on_response(std::move(response), nullptr);
        }
        catch (const exception& e)
        {
            LOG(ERROR, LOG_TAG) << "Server::onMessageReceived exception: " << e.what() << ", message: " << request->to_json().dump() << "\n";
            auto response = std::make_shared<jsonrpcpp::InternalErrorException>(e.what(), request->id());
            on_response(std::move(response), nullptr);
        }
    }
    else
    {
        LOG(ERROR, LOG_TAG) << "Method not found: " << request->method() << "\n";
        auto response = std::make_shared<jsonrpcpp::MethodNotFoundException>(request->id());
        on_response(std::move(response), nullptr);
    }
}


void Server::onMessageReceived(std::shared_ptr<ControlSession> controlSession, const std::string& message, const ResponseHandler& response_handler)
{
    // LOG(DEBUG, LOG_TAG) << "onMessageReceived: " << message << "\n";
    std::lock_guard<std::mutex> lock(Config::instance().getMutex());
    jsonrpcpp::entity_ptr entity(nullptr);
    try
    {
        entity = jsonrpcpp::Parser::do_parse(message);
        if (!entity)
            return response_handler("");
    }
    catch (const jsonrpcpp::ParseErrorException& e)
    {
        return response_handler(e.to_json().dump());
    }
    catch (const std::exception& e)
    {
        return response_handler(jsonrpcpp::ParseErrorException(e.what()).to_json().dump());
    }

    jsonrpcpp::entity_ptr response(nullptr);
    jsonrpcpp::notification_ptr notification(nullptr);
    if (entity->is_request())
    {
        jsonrpcpp::request_ptr request = dynamic_pointer_cast<jsonrpcpp::Request>(entity);
        const bool activity_query = request->method() == "Server.GetActivityLog";
        return processRequest(
            request, *controlSession,
            [this, controlSession, response_handler, activity_query](const jsonrpcpp::entity_ptr& response, const jsonrpcpp::notification_ptr& notification)
        {
            // if (controlSession->authinfo.isAuthenticated())
            // {
            //     LOG(INFO, LOG_TAG) << "Request auth info - username: " << controlSession->authinfo->username()
            //                        << ", valid: " << controlSession->authinfo->valid() << "\n";
            // }
            if (!activity_query)
                saveConfig();
            ////cout << "Request:      " << request->to_json().dump() << "\n";
            if (notification)
            {
                ////cout << "Notification: " << notification->to_json().dump() << "\n";
                controlServer_->send(notification->to_json().dump(), controlSession.get());
            }
            if (response)
            {
                ////cout << "Response:     " << response->to_json().dump() << "\n";
                return response_handler(response->to_json().dump());
            }
            return response_handler("");
        });
    }
    else if (entity->is_batch())
    {
        /// Attention: this will only work as long as the response handler in processRequest is called synchronously. One way to do this is to remove the outer
        /// loop and to call the next processRequest with
        /// This is true for volume changes, which is the only batch request, but not for Control commands!
        jsonrpcpp::batch_ptr batch = dynamic_pointer_cast<jsonrpcpp::Batch>(entity);
        ////cout << "Batch: " << batch->to_json().dump() << "\n";
        jsonrpcpp::Batch responseBatch;
        jsonrpcpp::Batch notificationBatch;
        bool activity_queries_only = true;
        for (const auto& batch_entity : batch->entities)
        {
            if (batch_entity->is_request())
            {
                jsonrpcpp::request_ptr request = dynamic_pointer_cast<jsonrpcpp::Request>(batch_entity);
                activity_queries_only = activity_queries_only && request->method() == "Server.GetActivityLog";
                processRequest(request, *controlSession,
                               [controlSession, response_handler, &responseBatch, &notificationBatch](const jsonrpcpp::entity_ptr& response,
                                                                                                      const jsonrpcpp::notification_ptr& notification)
                {
                    if (response != nullptr)
                        responseBatch.add_ptr(response);
                    if (notification != nullptr)
                        notificationBatch.add_ptr(notification);
                });
            }
        }
        if (!activity_queries_only)
            saveConfig();
        if (!notificationBatch.entities.empty())
            controlServer_->send(notificationBatch.to_json().dump(), controlSession.get());
        if (!responseBatch.entities.empty())
            return response_handler(responseBatch.to_json().dump());
        return response_handler("");
    }
    return response_handler("");
}



void Server::onMessageReceived(const std::shared_ptr<StreamSession>& streamSession, const msg::BaseMessage& baseMessage, char* buffer)
{
    LOG(DEBUG, LOG_TAG) << "onMessageReceived: " << baseMessage.type << ", size: " << baseMessage.size << ", id: " << baseMessage.id
                        << ", refers: " << baseMessage.refersTo << ", sent: " << baseMessage.sent.sec << "," << baseMessage.sent.usec
                        << ", recv: " << baseMessage.received.sec << "," << baseMessage.received.usec << "\n";

    std::lock_guard<std::mutex> lock(Config::instance().getMutex());
    if (baseMessage.type == message_type::kTime)
    {
        auto timeMsg = make_shared<msg::Time>();
        timeMsg->deserialize(baseMessage, buffer);
        timeMsg->refersTo = timeMsg->id;
        timeMsg->latency = timeMsg->received - timeMsg->sent;
        // LOG(INFO, LOG_TAG) << "Latency sec: " << timeMsg.latency.sec << ", usec: " << timeMsg.latency.usec << ", refers to: " << timeMsg.refersTo <<
        // "\n";
        streamSession->send(timeMsg);

        // refresh streamSession state
        ClientInfoPtr client = Config::instance().getClientInfo(streamSession->clientId);
        if (client != nullptr)
        {
            chronos::systemtimeofday(&client->lastSeen);
            client->connected = true;
        }
    }
    else if (baseMessage.type == message_type::kClientInfo)
    {
        ClientInfoPtr clientInfo = Config::instance().getClientInfo(streamSession->clientId);
        if (clientInfo == nullptr)
        {
            LOG(ERROR, LOG_TAG) << "client not found: " << streamSession->clientId << "\n";
            return;
        }
        msg::ClientInfo infoMsg;
        infoMsg.deserialize(baseMessage, buffer);

        auto before = clientInfo->config.volume.toJson();
        clientInfo->config.volume.percent = infoMsg.getVolume();
        clientInfo->config.volume.muted = infoMsg.isMuted();
        auto volume = clientInfo->config.volume.toJson();
        if (before != volume)
        {
            auto actor = activityActor(streamSession->getIP(), "snapclient", streamSession->authinfo, settings_.auth.enabled);
            actor["client_id"] = streamSession->clientId;
            if (Config::instance().recordActivity("Client.ReportVolume", "client", clientInfo->id, std::move(before), volume, std::move(actor)))
                scheduleActivitySave();
        }
        jsonrpcpp::notification_ptr notification =
            make_shared<jsonrpcpp::Notification>("Client.OnVolumeChanged", jsonrpcpp::Parameter("id", streamSession->clientId, "volume", volume));
        controlServer_->send(notification->to_json().dump());
    }
    else if (baseMessage.type == message_type::kHello)
    {
        msg::Hello helloMsg;
        helloMsg.deserialize(baseMessage, buffer);
        streamSession->clientId = helloMsg.getUniqueId();
        auto auth = helloMsg.getAuth();
        // TODO: don't log passwords
        LOG(INFO, LOG_TAG) << "Hello from " << streamSession->clientId << ", host: " << helloMsg.getHostName() << ", v" << helloMsg.getVersion()
                           << ", ClientName: " << helloMsg.getClientName() << ", OS: " << helloMsg.getOS() << ", Arch: " << helloMsg.getArch()
                           << ", Protocol version: " << helloMsg.getProtocolVersion() << ", Auth: " << auth.value_or(msg::Hello::Auth{}).toJson().dump()
                           << "\n";

        if (settings_.auth.enabled)
        {
            ErrorCode ec;
            if (auth.has_value())
                ec = streamSession->authinfo.authenticate(auth->scheme, auth->param);

            std::shared_ptr<msg::Error> error_msg;
            if (!auth.has_value() || ec)
            {
                if (ec)
                    LOG(ERROR, LOG_TAG) << "Authentication failed: " << ec.detailed_message() << "\n";
                else
                    LOG(ERROR, LOG_TAG) << "Authentication required\n";
                error_msg = make_shared<msg::Error>(401, "Unauthorized", ec ? ec.detailed_message() : "Authentication required");
            }
            else if (!streamSession->authinfo.hasPermission("Streaming"))
            {
                std::string error = "Permission 'Streaming' missing";
                LOG(ERROR, LOG_TAG) << error << "\n";
                error_msg = make_shared<msg::Error>(403, "Forbidden", error);
            }

            if (error_msg)
            {
                error_msg->refersTo = helloMsg.id;
                streamSession->send(error_msg, [streamSession](boost::system::error_code ec, std::size_t length)
                {
                    LOG(DEBUG, LOG_TAG) << "Sent result: " << ec << ", len: " << length << "\n";
                    streamSession->stop();
                });
                return;
            }
        }

        bool newGroup(false);
        GroupPtr group = Config::instance().getGroupFromClient(streamSession->clientId);
        if (group == nullptr)
        {
            group = Config::instance().addClientInfo(streamSession->clientId);
            newGroup = true;
        }

        ClientInfoPtr client = group->getClient(streamSession->clientId);
        if (newGroup)
        {
            client->config.volume.percent = settings_.streamingclient.initialVolume;
        }

        LOG(DEBUG, LOG_TAG) << "Sending ServerSettings to " << streamSession->clientId << "\n";
        auto serverSettings = make_shared<msg::ServerSettings>();
        serverSettings->setVolume(client->config.volume.percent);
        serverSettings->setMuted(client->config.volume.muted || group->muted);
        serverSettings->setLatency(client->config.latency);
        serverSettings->setBufferMs(settings_.stream.bufferMs);
        serverSettings->refersTo = helloMsg.id;
        streamSession->send(serverSettings);

        client->host.mac = helloMsg.getMacAddress();
        client->host.ip = streamSession->getIP();
        client->host.name = helloMsg.getHostName();
        client->host.os = helloMsg.getOS();
        client->host.arch = helloMsg.getArch();
        client->snapclient.version = helloMsg.getVersion();
        client->snapclient.name = helloMsg.getClientName();
        client->snapclient.protocolVersion = helloMsg.getProtocolVersion();
        client->config.instance = helloMsg.getInstance();
        client->connected = true;
        chronos::systemtimeofday(&client->lastSeen);

        // Assign and update stream
        PcmStreamPtr stream = streamManager_->getStream(group->streamId);
        if (!stream)
        {
            stream = streamManager_->getDefaultStream();
            group->streamId = stream->getId();
        }
        LOG(DEBUG, LOG_TAG) << "Group: " << group->id << ", stream: " << group->streamId << "\n";

        saveConfig();

        // LOG(DEBUG, LOG_TAG) << "Sending meta data to " << streamSession->clientId << "\n";
        // streamSession->send(stream->getMeta());
        streamSession->setPcmStream(stream);
        auto headerChunk = stream->getHeader();
        LOG(DEBUG, LOG_TAG) << "Sending codec header to " << streamSession->clientId << "\n";
        streamSession->send(headerChunk);

        if (newGroup)
        {
            // clang-format off
            // Notification: {"jsonrpc":"2.0","method":"Server.OnUpdate","params":{"server":{"groups":[{"clients":[{"config":{"instance":2,"latency":6,"name":"123 456","volume":{"muted":false,"percent":48}},"connected":true,"host":{"arch":"x86_64","ip":"127.0.0.1","mac":"00:21:6a:7d:74:fc","name":"T400","os":"Linux Mint 17.3 Rosa"},"id":"00:21:6a:7d:74:fc#2","lastSeen":{"sec":1488025796,"usec":714671},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.10.0"}}],"id":"4dcc4e3b-c699-a04b-7f0c-8260d23c43e1","muted":false,"name":"","stream_id":"stream 2"},{"clients":[{"config":{"instance":1,"latency":0,"name":"","volume":{"muted":false,"percent":100}},"connected":true,"host":{"arch":"x86_64","ip":"127.0.0.1","mac":"00:21:6a:7d:74:fc","name":"T400","os":"Linux Mint 17.3 Rosa"},"id":"00:21:6a:7d:74:fc","lastSeen":{"sec":1488025798,"usec":728305},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.10.0"}}],"id":"c5da8f7a-f377-1e51-8266-c5cc61099b71","muted":false,"name":"","stream_id":"stream 1"}],"server":{"host":{"arch":"x86_64","ip":"","mac":"","name":"T400","os":"Linux Mint 17.3 Rosa"},"snapserver":{"controlProtocolVersion":1,"name":"Snapserver","protocolVersion":1,"version":"0.10.0"}},"streams":[{"id":"stream 1","status":"idle","uri":{"fragment":"","host":"","path":"/tmp/snapfifo","query":{"chunk_ms":"20","codec":"flac","name":"stream 1","sampleformat":"48000:16:2"},"raw":"pipe:///tmp/snapfifo?name=stream 1","scheme":"pipe"}},{"id":"stream 2","status":"idle","uri":{"fragment":"","host":"","path":"/tmp/snapfifo","query":{"chunk_ms":"20","codec":"flac","name":"stream 2","sampleformat":"48000:16:2"},"raw":"pipe:///tmp/snapfifo?name=stream 2","scheme":"pipe"}}]}}}
            // clang-format on
            json server = Config::instance().getServerStatus(streamManager_->toJson());
            json notification = jsonrpcpp::Notification("Server.OnUpdate", jsonrpcpp::Parameter("server", server)).to_json();
            controlServer_->send(notification.dump());
        }
        else
        {
            // clang-format off
            // Notification: {"jsonrpc":"2.0","method":"Client.OnConnect","params":{"client":{"config":{"instance":1,"latency":0,"name":"","volume":{"muted":false,"percent":81}},"connected":true,"host":{"arch":"x86_64","ip":"192.168.0.54","mac":"00:21:6a:7d:74:fc","name":"T400","os":"Linux Mint 17.3 Rosa"},"id":"00:21:6a:7d:74:fc","lastSeen":{"sec":1488025524,"usec":876332},"snapclient":{"name":"Snapclient","protocolVersion":2,"version":"0.10.0"}},"id":"00:21:6a:7d:74:fc"}}
            // clang-format on
            json notification = jsonrpcpp::Notification("Client.OnConnect", jsonrpcpp::Parameter("id", client->id, "client", client->toJson())).to_json();
            controlServer_->send(notification.dump());
            // cout << "Notification: " << notification.dump() << "\n";
        }
        //		cout << Config::instance().getServerStatus(streamManager_->toJson()).dump(4) << "\n";
        //		cout << group->toJson().dump(4) << "\n";
    }
}


void Server::saveConfig(const std::chrono::milliseconds& deferred)
{
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    config_timer_.cancel();
    config_timer_.expires_after(deferred);
    config_timer_.async_wait([](const boost::system::error_code& ec)
    {
        if (!ec)
        {
            LOG(DEBUG, LOG_TAG) << "Saving config\n";
            Config::instance().save();
        }
    });
}


void Server::scheduleActivitySave()
{
    if (activity_timer_.expiry() > std::chrono::steady_clock::now())
        return;

    activity_timer_.expires_after(std::chrono::seconds(2));
    activity_timer_.async_wait([](const boost::system::error_code& ec)
    {
        if (!ec)
            Config::instance().saveActivityLog();
    });
}


void Server::start()
{
    try
    {
        controlServer_ = std::make_unique<ControlServer>(io_context_, settings_, this);
        streamServer_ = std::make_unique<StreamServer>(io_context_, settings_, this);
        streamManager_ = std::make_unique<StreamManager>(this, io_context_, settings_);

        // Add normal sources first
        for (const auto& sourceUri : settings_.stream.sources)
        {
            StreamUri streamUri(sourceUri);
            if (streamUri.scheme == "meta")
                continue;
            PcmStreamPtr stream = streamManager_->addStream(streamUri, PcmStream::Source::config);
            if (stream)
                LOG(INFO, LOG_TAG) << "Stream: " << stream->getUri().toJson() << "\n";
        }
        // Add meta sources second
        for (const auto& sourceUri : settings_.stream.sources)
        {
            StreamUri streamUri(sourceUri);
            if (streamUri.scheme != "meta")
                continue;
            PcmStreamPtr stream = streamManager_->addStream(streamUri, PcmStream::Source::config);
            if (stream)
                LOG(INFO, LOG_TAG) << "Stream: " << stream->getUri().toJson() << "\n";
        }

        // Validate the default source if set
        if (settings_.stream.default_source.has_value() && streamManager_->getStream(settings_.stream.default_source.value()) == nullptr)
            throw SnapException("Default stream source: '" + settings_.stream.default_source.value() + "' not found");

        streamManager_->start();
        controlServer_->start();
        streamServer_->start();
    }
    catch (const std::exception& e)
    {
        LOG(NOTICE, LOG_TAG) << "Server::start: " << e.what() << "\n";
        stop();
        throw;
    }
}


void Server::stop()
{
    if (streamManager_)
    {
        streamManager_->stop();
        streamManager_ = nullptr;
    }

    if (controlServer_)
    {
        controlServer_->stop();
        controlServer_ = nullptr;
    }

    if (streamServer_)
    {
        streamServer_->stop();
        streamServer_ = nullptr;
    }
}
