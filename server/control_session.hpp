/***
    This file is part of snapcast
    Copyright (C) 2014-2024  Johannes Pohl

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

// local headers
#include "authinfo.hpp"
#include "server_settings.hpp"

// 3rd party headers
#include <boost/asio/ip/tcp.hpp>

// standard headers
#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <string_view>


class ControlSession;
class StreamSession;

/// Interface: callback for a received message.
class ControlMessageReceiver
{
public:
    /// Response callback function for requests
    using ResponseHandler = std::function<void(const std::string& response)>;
    // TODO: rename, error handling
    /// Called when a comtrol message @p message is received by @p session, response is written to @p response_handler
    virtual void onMessageReceived(std::shared_ptr<ControlSession> session, const std::string& message, const ResponseHandler& response_handler) = 0;
    /// Called when a comtrol session is created
    virtual void onNewSession(std::shared_ptr<ControlSession> session) = 0;
    /// Called when a stream session is created
    virtual void onNewSession(std::shared_ptr<StreamSession> session) = 0;
};


/// Endpoint for a connected control client.
/**
 * Endpoint for a connected control client.
 * Messages are sent to the client with the "send" method.
 * Received messages from the client are passed to the ControlMessageReceiver callback
 */
class ControlSession : public std::enable_shared_from_this<ControlSession>
{
public:
    /// ctor. Received message from the client are passed to ControlMessageReceiver
    ControlSession(ControlMessageReceiver* receiver, const ServerSettings& settings, const boost::asio::ip::tcp::socket& socket, const char* transport)
        : authinfo(settings.auth), message_receiver_(receiver), transport_(transport)
    {
        boost::system::error_code ec;
        const auto endpoint = socket.remote_endpoint(ec);
        if (!ec)
            peer_ip_ = endpoint.address().to_string();
    }
    virtual ~ControlSession() = default;
    /// Start the control session
    virtual void start() = 0;
    /// Stop the control session
    virtual void stop() = 0;

    /// Sends a message to the client (asynchronous)
    virtual void sendAsync(const std::string& message) = 0;

    /// @return the address observed on the control socket
    const std::string& peerIp() const
    {
        return peer_ip_;
    }

    /// @return the control transport name
    const char* transport() const
    {
        return transport_;
    }

    /// @return the client-provided user agent, if available
    const std::string& userAgent() const
    {
        return user_agent_;
    }

    /// Authentication info attached to this session
    AuthInfo authinfo;

protected:
    /// Capture a bounded, printable user agent for the activity log.
    void setUserAgent(std::string_view agent)
    {
        user_agent_.assign(agent.substr(0, 256));
        std::replace_if(user_agent_.begin(), user_agent_.end(), [](unsigned char ch) { return ch < 32 || ch > 126; }, '?');
    }

    /// The control message receiver
    ControlMessageReceiver* message_receiver_;

private:
    std::string peer_ip_;
    std::string user_agent_;
    const char* transport_;
};
