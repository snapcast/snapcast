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
#include "tcp_stream.hpp"

// local headers
#include "common/aixlog.hpp"
#include "common/snap_exception.hpp"
#include "common/str_compat.hpp"

// 3rd party headers
#include <boost/asio/connect.hpp>

// standard headers
#include <cstdint>
#include <memory>


using namespace std;

namespace streamreader
{

static constexpr auto LOG_TAG = "TcpStream";

TcpStream::TcpStream(PcmStream::Listener* pcmListener, boost::asio::io_context& ioc, const ServerSettings& server_settings, const StreamUri& uri,
                     PcmStream::Source source)
    : AsioStream<tcp::socket>(pcmListener, ioc, server_settings, uri, source), resolver_(strand_), reconnect_timer_(ioc)
{
    static constexpr uint16_t DEFAULT_PORT = 4953;
    host_ = uri_.host;
    port_ = uri_.port.value_or(DEFAULT_PORT);

    auto mode = uri_.getQuery("mode", "server");
    if (mode == "server")
        is_server_ = true;
    else if (mode == "client")
        is_server_ = false;
    else
        throw SnapException("mode must be 'client' or 'server'");

    port_ = cpt::stoi(uri_.getQuery("port", cpt::to_string(port_)), port_);

    LOG(INFO, LOG_TAG) << "TcpStream host: " << host_ << ", port: " << port_ << ", is server: " << is_server_ << "\n";
    if (is_server_)
        acceptor_ = make_unique<tcp::acceptor>(strand_, tcp::endpoint(boost::asio::ip::make_address(host_), port_));
}


void TcpStream::connect()
{
    if (!active_)
        return;

    if (is_server_)
    {
        acceptor_->async_accept([this, self = shared_from_this()](boost::system::error_code ec, tcp::socket socket)
        {
            if (!ec)
            {
                LOG(DEBUG, LOG_TAG) << "New client connection\n";
                stream_ = make_unique<tcp::socket>(std::move(socket));
                on_connect();
            }
            else
            {
                LOG(ERROR, LOG_TAG) << "Accept failed: " << ec.message() << "\n";
            }
        });
    }
    else
    {
        stream_ = make_unique<tcp::socket>(strand_);
        // Resolve on every attempt, the address of the host might have changed
        resolver_.async_resolve(host_, cpt::to_string(port_),
                                [this, self = shared_from_this()](const boost::system::error_code& ec, const tcp::resolver::results_type& endpoints)
        {
            if (!active_ || (ec == boost::asio::error::operation_aborted))
                return;

            if (ec)
            {
                LOG(DEBUG, LOG_TAG) << "Failed to resolve host '" << host_ << "': " << ec.message() << "\n";
                wait(reconnect_timer_, 1s, [this, self = shared_from_this()] { connect(); });
                return;
            }

            boost::asio::async_connect(*stream_, endpoints,
                                       [this, self = shared_from_this()](const boost::system::error_code& connect_ec, const tcp::endpoint& endpoint)
            {
                if (!active_ || (connect_ec == boost::asio::error::operation_aborted))
                    return;

                if (!connect_ec)
                {
                    LOG(DEBUG, LOG_TAG) << "Connected to " << endpoint << "\n";
                    on_connect();
                }
                else
                {
                    LOG(DEBUG, LOG_TAG) << "Connect failed: " << connect_ec.message() << "\n";
                    wait(reconnect_timer_, 1s, [this, self = shared_from_this()] { connect(); });
                }
            });
        });
    }
}


void TcpStream::disconnect()
{
    reconnect_timer_.cancel();
    resolver_.cancel();
    if (acceptor_)
        acceptor_->cancel();
    AsioStream<tcp::socket>::disconnect();
}


} // namespace streamreader
