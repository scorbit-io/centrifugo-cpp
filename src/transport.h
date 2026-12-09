#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <random>
#include <unordered_set>
#include <variant>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/signals2/signal.hpp>
#include <boost/outcome/outcome.hpp>
#include <nlohmann/json.hpp>

#include <centrifugo/common.h>
#include <centrifugo/error.h>
#include <utility>
#include "protocol_all.h"

namespace centrifugo {

namespace chrono = std::chrono;
namespace net = boost::asio;
namespace beast = boost::beast;
namespace websocket = beast::websocket;
namespace outcome = boost::outcome_v2;
using json = nlohmann::json;
using tcp = net::ip::tcp;

// Centrifugo close codes: 3000-3499 and 4000-4499 ask the client to reconnect,
// 3500-3999 and 4500-4999 end the session. Anything else reconnects.
constexpr auto isTerminalDisconnectCode(int const code) -> bool
{
    return (code >= 3500 && code < 4000) || (code >= 4500 && code < 5000);
}

struct UrlComponents {
    std::string host;
    std::string port;
    std::string path;
    bool secure = false;
};

// Calls handler only while *alive, and keeps the connection it was started on (keep) alive
// until it completes: asio's composed operations touch their stream even when aborted. Callable
// exactly as handler is, so asio's overload checks (async_connect probes for a connect
// condition) see the handler's own signature.
template<typename F>
struct Guarded {
    std::shared_ptr<bool> alive;
    std::shared_ptr<void> keep;
    F handler;

    template<typename... Args>
    auto operator()(Args &&...args) -> decltype(std::declval<F &>()(std::forward<Args>(args)...))
    {
        if (*alive) {
            handler(std::forward<Args>(args)...);
        }
    }
};

class Transport
{
public:
    using ConnectingSignal = boost::signals2::signal<void(Error const &)>;
    using ConnectedSignal = boost::signals2::signal<void(ConnectResult const &)>;
    using DisconnectedSignal = boost::signals2::signal<void(Error const &)>;
    using ReplyReceivedSignal = boost::signals2::signal<void(Reply const &)>;
    using ErrorSignal = boost::signals2::signal<void(Error const &)>;
    using ConnectSubsProvider =
            std::function<std::unordered_map<std::string, ConnectSubRequest>()>;

    Transport(net::strand<net::io_context::executor_type> const &strand, std::string &&url,
              ClientConfig &&config);
    // Handlers still pending afterwards do nothing; destroy on the strand.
    ~Transport();

    Transport(Transport const &) = delete;
    auto operator=(Transport const &) -> Transport & = delete;

    auto state() const -> ConnectionState;
    auto config() const -> ClientConfig const & { return config_; }
    auto executor() -> net::any_io_executor { return resolver_.get_executor(); }
    auto sentCommands() const -> std::unordered_map<std::uint32_t, Command> const &;

    auto initialConnect() -> outcome::result<void, Error>;
    auto disconnect(Error const &error = {ErrorType::NoError, "disconnect called"}) -> void;

    template<typename T>
    auto send(T &&message) -> void
    {
        if constexpr (std::is_same_v<std::decay_t<T>, Command>) {
            send(json(message), std::forward<T>(message));
        } else {
            send(json(message), Command {});
        }
    }

    auto send(json const &j, Command &&cmd) -> void;

    auto onConnecting() -> ConnectingSignal & { return connectingSignal_; }
    auto onConnected() -> ConnectedSignal & { return connectedSignal_; }
    auto onDisconnected() -> DisconnectedSignal & { return disconnectedSignal_; }
    auto onReplyReceived() -> ReplyReceivedSignal & { return replyReceivedSignal_; }
    auto onError() -> ErrorSignal & { return errorSignal_; }
    auto onSslContextConfigure(std::function<bool(boost::asio::ssl::context &sslContext)> callback)
            -> void
    {
        sslContextConfigureCallback_ = std::move(callback);
    }
    // Supplies recovery positions of server-side subscriptions for each connect command.
    auto setConnectSubsProvider(ConnectSubsProvider provider) -> void
    {
        connectSubsProvider_ = std::move(provider);
    }

private:
    auto connect() -> void;
    auto reconnect(Error const &reason = {}) -> void;
    auto handShake() -> void;
    auto read() -> void;
    auto handleReceivedMsg(json const &json) -> void;
    auto sendConnectCmd() -> void;
    auto flush() -> void;
    // getToken's token; a failure or an empty token is an Error, retried by the caller.
    auto acquireToken() -> outcome::result<std::string, Error>;
    auto closeConnection() -> void;
    auto startPingTimer() -> void;
    auto startTokenRefreshTimer(std::uint32_t ttlSeconds) -> void;
    auto armTokenRefresh(chrono::milliseconds delay) -> void;
    auto calculateBackoffDelay(std::uint32_t attempts) -> std::chrono::milliseconds;

    template<typename F>
    auto withWs(F &&func) -> decltype(auto)
    {
        return std::visit(std::forward<F>(func), conn_->ws);
    }

    // A completion handler that does nothing once this transport is destroyed, and keeps the
    // current connection's stream alive until it runs.
    template<typename F>
    auto guarded(F &&handler) -> Guarded<std::decay_t<F>>
    {
        return {alive_, conn_, std::forward<F>(handler)};
    }

    template<typename... Args>
    auto setState(ConnectionState newState, Args &&...args) -> void
    {
        if (state_ == newState)
            return;

        state_ = newState;
        if (state_ != ConnectionState::Connected) {
            // Unsent commands belong to the lost connection; a new one starts with connect.
            pendingWrites_.clear();
            pendingCommands_.clear();
            connectionCommands_.clear();
        }
        if constexpr ((std::is_same_v<std::decay_t<Args>, Error> && ...)) {
            if (state_ == ConnectionState::Connecting) {
                connectingSignal_(std::forward<Args>(args)...);
            } else if (state_ == ConnectionState::Disconnected) {
                disconnectedSignal_(std::forward<Args>(args)...);
            }
        } else if constexpr ((std::is_same_v<std::decay_t<Args>, ConnectResult> && ...)) {
            connectedSignal_(std::forward<Args>(args)...);
        }
    }

    template <typename StreamType, typename... Args>
    void resetWebSocket(Args&&... args) {
        // 1. Cancel and close any pending operations on the old stream
        withWs([](auto& ws) {
            beast::error_code ignore;
            beast::get_lowest_layer(ws).cancel(ignore);
            beast::get_lowest_layer(ws).close(ignore);
        });

        // 2. A new connection: the old one lives on in its pending handlers until they finish
        conn_ = std::make_shared<Connection>(std::in_place_type<StreamType>,
                                             std::forward<Args>(args)...);
    }

private:
    using WsStream = websocket::stream<tcp::socket>;
    using WssStream = websocket::stream<beast::ssl_stream<tcp::socket>>;
    using WebSocketVariant = std::variant<WsStream, WssStream>;

    // One connection attempt's stream and read buffer, shared with its pending handlers.
    struct Connection {
        template<typename Stream, typename... Args>
        explicit Connection(std::in_place_type_t<Stream> type, Args &&...args)
            : ws {type, std::forward<Args>(args)...}
        {
        }

        WebSocketVariant ws;
        beast::flat_buffer buffer;
    };

    // A connect step of an attempt that was disconnected or superseded must not act on its result.
    auto stale(Connection const *attempt) const -> bool
    {
        return state_ == ConnectionState::Disconnected || attempt != conn_.get();
    }

    // Shared with every pending handler; false once the transport is destroyed.
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

    ClientConfig config_;
    std::string url_;

    tcp::resolver resolver_;
    std::optional<net::ssl::context> sslContext_;
    std::shared_ptr<Connection> conn_;
    net::steady_timer reconnectTimer_;
    net::steady_timer pingTimer_;
    net::steady_timer tokenRefreshTimer_;
    std::mt19937 rng_;

    ConnectionState state_ = ConnectionState::Disconnected;
    UrlComponents urlComponents_;
    std::string clientId_;
    chrono::seconds pingInterval_;
    std::uint32_t reconnectAttempts_ = 0;
    std::uint32_t refreshAttempts_ = 0;
    // Bumped by each connect(): tells a getToken that started another connect from this one.
    std::uint64_t connectAttempt_ = 0;
    std::unordered_map<std::uint32_t, Command> sentCommands_;
    // Ids of connect and refresh commands: only their 109 replies mean the connection token.
    std::unordered_set<std::uint32_t> connectionCommands_;
    std::string token_;

    // deferred writes
    std::string pendingWrites_;
    std::vector<Command> pendingCommands_;
    bool isWriting_ = false;

    ConnectingSignal connectingSignal_;
    ConnectedSignal connectedSignal_;
    DisconnectedSignal disconnectedSignal_;
    ReplyReceivedSignal replyReceivedSignal_;
    ErrorSignal errorSignal_;

    std::function<bool(boost::asio::ssl::context &)> sslContextConfigureCallback_;
    ConnectSubsProvider connectSubsProvider_;
};

}
