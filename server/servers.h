//
// The three TCP servers (control, message, data), speaking protocol version 1 (docs/protocol.md).
//

#ifndef SERVER_SERVERS_H
#define SERVER_SERVERS_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <syncstream>
#include <thread>
#include <utility>
#include <vector>

#include "pending_frames.h"
#include "protocol.h"
#include "rc_utils.h"


/*
 * TCP server base class
 *
 * Owns the listening port and the worker thread. The worker opens the port and calls serve(),
 * which subclasses implement. Anything that escapes serve() is logged, and the port is opened again.
 *
 * Every new connection must first complete the handshake (protocol.md §3): the client's Hello is
 * read without blocking, alongside whatever the server is already doing, and only a connection whose
 * Hello is valid is handed to the subclass. A connection that fails its handshake is closed without
 * disturbing the clients already there.
 *
 * Call start() once the object is fully constructed and its callbacks are set: the worker calls
 * virtual functions, so it must not run while a subclass is still being built. Each concrete server
 * class calls stop() in its own destructor, so the worker never runs on a part of the object that
 * has already been destroyed.
 *
 * The worker waits with poll(). Other threads never touch a client socket; they queue work and
 * call wake(), which makes the worker's poll() return.
 */


class TCPServer
{
public:

    // name says which server this is in the log: "Control" gives "Control server: ...".
    TCPServer(int port, bool noDelay, protocol::Role role, std::string name = "Unnamed");
    virtual ~TCPServer();

    TCPServer(const TCPServer&) = delete;
    TCPServer& operator=(const TCPServer&) = delete;

    void start();
    void stop();

    bool connected() const;
    int getPort() const;
    const std::string& getName() const;

    // Set before start(). Called on the worker thread with each protocol problem, already logged, so it
    // can be reported on the message port. It must not wait for a thread that may be calling this server.
    void setProblemCallback(std::function<void(const std::string&)> callback);

    // Client socket settings: a dead peer is noticed after about 5 + 2 * 3 = 11 s without traffic,
    // and a client that stops reading makes a blocked write fail after the send timeout.
    static constexpr int KEEPALIVE_IDLE_S = 5;
    static constexpr int KEEPALIVE_INTERVAL_S = 2;
    static constexpr int KEEPALIVE_COUNT = 3;
    static constexpr std::chrono::seconds SEND_TIMEOUT{5};

protected:

    // A connection whose Hello was valid, and which has been sent the server's Hello.
    struct NewClient
    {
        int fd;
        uint64_t clientId;
        std::string peer;   // address:port, for the log
    };

    // Runs on the worker thread while the port is open, and returns once running_ is false.
    virtual void serve() = 0;

    // Worker thread only. watchNewConnections() adds the listening socket and every connection still
    // in its handshake to fds; after poll(), serviceNewConnections() takes the results from index first
    // on, accepts and reads what is waiting, and returns the connections that completed their handshake,
    // oldest first.
    void watchNewConnections(std::vector<pollfd>& fds) const;
    std::vector<NewClient> serviceNewConnections(const std::vector<pollfd>& fds, size_t first);

    // Log a protocol problem and pass it to the problem callback.
    void reportProblem(const std::string& text);

    // Any thread: make the worker's poll() return.
    void wake();

    // Worker thread only.
    void drainWake();
    int wakeFd() const;
    void waitWhileRunning(std::chrono::milliseconds duration);

    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};

private:

    // A connection waiting for its Hello.
    struct Handshake
    {
        int fd;
        std::string peer;
        std::string received;
        std::chrono::steady_clock::time_point deadline;
    };

    void run();
    int openListeningSocket();
    void acceptConnection();
    void configureClientSocket(int fd) const;

    // Read what has arrived of a Hello. Returns a client if the handshake is complete and valid; sets
    // failure if the connection must be closed; otherwise it is still waiting.
    std::optional<NewClient> continueHandshake(Handshake& handshake, short events, std::string& failure);

    void closeHandshakes();

    int port_;
    bool noDelay_;
    protocol::Role role_;
    std::string name_;
    int wakeFd_;

    // Worker thread only.
    int listenFd_ = -1;
    std::vector<Handshake> handshakes_;

    std::function<void(const std::string&)> problemCallback_ = [](const std::string&) {};

    std::thread worker_;
};


inline TCPServer::TCPServer(int port, bool noDelay, protocol::Role role, std::string name)
    : port_(port), noDelay_(noDelay), role_(role), name_(std::move(name))
{
    wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    if (wakeFd_ < 0)
        throw std::runtime_error(std::format("eventfd failed: {}", std::strerror(errno)));
}


inline TCPServer::~TCPServer()
{
    stop();
    close(wakeFd_);
}


inline void TCPServer::start()
{
    if (worker_.joinable())
        return; // already started

    running_ = true;
    worker_ = std::thread(&TCPServer::run, this);
}


inline void TCPServer::stop()
{
    // Not started, or already stopped (for example by a derived class's destructor).
    if (!worker_.joinable())
        return;

    running_ = false;
    wake();

    std::cout << std::format("{} server: stopping\n", name_);
    worker_.join();
}


inline bool TCPServer::connected() const
{
    return connected_;
}


inline int TCPServer::getPort() const
{
    return port_;
}


inline const std::string& TCPServer::getName() const
{
    return name_;
}


inline void TCPServer::setProblemCallback(std::function<void(const std::string&)> callback)
{
    problemCallback_ = std::move(callback);
}


inline void TCPServer::reportProblem(const std::string& text)
{
    const std::string line = std::format("{} server: {}", name_, text);

    std::cerr << line << '\n';

    try
    {
        problemCallback_(line);
    }
    catch (...)
    {
        std::cerr << std::format("{} server: passing on a problem failed\n", name_);
    }
}


inline void TCPServer::wake()
{
    const uint64_t one = 1;

    // Can only fail if the counter is about to overflow, in which case the worker is woken anyway.
    [[maybe_unused]] ssize_t n = write(wakeFd_, &one, sizeof(one));
}


inline void TCPServer::drainWake()
{
    uint64_t count;

    [[maybe_unused]] ssize_t n = read(wakeFd_, &count, sizeof(count));
}


inline int TCPServer::wakeFd() const
{
    return wakeFd_;
}


/*
 * The worker thread. Nothing escapes it: an error is logged, and after a short wait the port is
 * opened again.
 */
inline void TCPServer::run()
{
    std::cout << std::format("{} server: starting\n", name_);

    while (running_)
    {

        try
        {
            listenFd_ = openListeningSocket();

            if (listenFd_ >= 0)
            {
                std::osyncstream(std::cout) << std::format("{} server: listening on port {}\n", name_, port_);
                serve();
            }
        }
        catch (const std::exception& e)
        {
            std::cerr << std::format("{} server: server error: {}. Restarting\n", name_, e.what());
        }
        catch (...)
        {
            std::cerr << std::format("{} server: unknown server error. Restarting\n", name_);
        }

        // Close the listening socket and any half-made connections however serve() ended, so the port
        // can be bound again.
        closeHandshakes();

        if (listenFd_ >= 0)
            close(listenFd_);

        listenFd_ = -1;
        connected_ = false;

        // Only waits after an error: when stopping, running_ is already false.
        waitWhileRunning(std::chrono::seconds(1));
    }

    std::cout << std::format("{} server: stopped\n", name_);
}


/*
 * Open a socket listening on port_. On failure, log it and try again every 2 s.
 * Returns -1 if the server is stopped first.
 */
inline int TCPServer::openListeningSocket()
{
    while (running_)
    {
        const char* step = "socket";
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

        if (fd >= 0)
        {
            // Lets a restarted server bind while connections from the last run are still closing.
            int on = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));

            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;
            addr.sin_port = htons(port_);

            step = "bind";
            if (bind(fd, (sockaddr*)&addr, sizeof(addr)) == 0)
            {
                step = "listen";
                if (listen(fd, 5) == 0)
                    return fd;
            }
        }

        const int error = errno;

        if (fd >= 0)
            close(fd);

        std::cerr << std::format("{} server: {} on port {} failed ({}), retrying in 2 s\n", name_, step, port_, std::strerror(error));

        waitWhileRunning(std::chrono::seconds(2));
    }

    return -1;
}


inline void TCPServer::watchNewConnections(std::vector<pollfd>& fds) const
{
    fds.push_back({listenFd_, POLLIN, 0});

    for (const Handshake& handshake : handshakes_)
        fds.push_back({handshake.fd, static_cast<short>(POLLIN | POLLRDHUP), 0});
}


inline std::vector<TCPServer::NewClient> TCPServer::serviceNewConnections(const std::vector<pollfd>& fds, size_t first)
{
    std::vector<NewClient> complete;
    std::vector<Handshake> waiting;

    // fds[first] is the listening socket; the handshakes follow it, in the same order as handshakes_.
    for (size_t i = 0; i < handshakes_.size(); i++)
    {
        Handshake& handshake = handshakes_[i];
        std::string failure;

        std::optional<NewClient> client = continueHandshake(handshake, fds[first + 1 + i].revents, failure);

        if (client)
        {
            std::cout << std::format("{} server: client 0x{:016X} connected from {}\n", name_, client->clientId, client->peer);
            complete.push_back(std::move(*client));
            continue;
        }

        if (!failure.empty())
        {
            close(handshake.fd);
            std::cout << std::format("{} server: connection from {} closed: {}\n", name_, handshake.peer, failure);
            continue;
        }

        waiting.push_back(std::move(handshake));
    }

    handshakes_ = std::move(waiting);

    // New connections last, so their sockets aren't looked up in this round's results.
    if (fds[first].revents & POLLIN)
        acceptConnection();

    return complete;
}


inline std::optional<TCPServer::NewClient> TCPServer::continueHandshake(Handshake& handshake, short events, std::string& failure)
{
    using namespace protocol;

    // Read what has arrived, never past the end of the Hello: anything after it is the port's own traffic.
    if (events & (POLLIN | POLLRDHUP | POLLERR | POLLHUP))
    {
        char bytes[sizeof(Hello)];
        const size_t wanted = sizeof(Hello) - handshake.received.size();

        const ssize_t n = recv(handshake.fd, bytes, wanted, MSG_DONTWAIT);

        if (n == 0)
        {
            failure = "it closed before completing its Hello";
            return std::nullopt;
        }

        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        {
            failure = std::format("reading its Hello failed: {}", std::strerror(errno));
            return std::nullopt;
        }

        if (n > 0)
            handshake.received.append(bytes, static_cast<size_t>(n));
    }

    // Still waiting.
    if (handshake.received.size() < sizeof(Hello))
    {
        if (std::chrono::steady_clock::now() > handshake.deadline)
            failure = std::format("no Hello within {} s", HANDSHAKE_TIMEOUT.count());

        return std::nullopt;
    }

    const Hello hello = readStruct<Hello>(handshake.received);

    // Not this protocol at all: close without answering.
    if (hello.magic != HELLO_MAGIC)
    {
        failure = std::format("its Hello has the wrong magic number (0x{:08X})", hello.magic);
        reportProblem(std::format("protocol error from {}: {}", handshake.peer, failure));
        return std::nullopt;
    }

    // The server's Hello, echoing the client's ID. Sent on a mismatch too, so the client can see why.
    const std::string reply = encodeHello(role_, hello.client_id);
    const bool sent = ::send(handshake.fd, reply.data(), reply.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(reply.size());

    if (hello.version != VERSION || hello.role != static_cast<uint8_t>(role_))
    {
        failure = std::format("it asked for version {} and role {}; this is version {}, role {} ({} port)",
            hello.version, hello.role, VERSION, static_cast<int>(role_), roleName(role_));
        reportProblem(std::format("protocol error from {}: {}", handshake.peer, failure));
        return std::nullopt;
    }

    if (!sent)
    {
        failure = std::format("sending the server's Hello failed: {}", std::strerror(errno));
        return std::nullopt;
    }

    return NewClient{handshake.fd, hello.client_id, handshake.peer};
}


/*
 * Accept a waiting connection, apply the client socket settings, and start its handshake.
 */
inline void TCPServer::acceptConnection()
{
    sockaddr_in address{};
    socklen_t length = sizeof(address);

    int fd = accept4(listenFd_, (sockaddr*)&address, &length, SOCK_CLOEXEC);

    if (fd < 0)
    {
        std::cerr << std::format("{} server: accept failed ({})\n", name_, std::strerror(errno));

        // A failure that repeats (for example, out of file descriptors) must not spin the worker.
        waitWhileRunning(std::chrono::milliseconds(100));
        return;
    }

    configureClientSocket(fd);

    char text[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text));

    const std::string peer = std::format("{}:{}", text, ntohs(address.sin_port));

    std::cout << std::format("{} server: connection from {}, waiting for its Hello\n", name_, peer);

    handshakes_.push_back(Handshake{fd, peer, "", std::chrono::steady_clock::now() + protocol::HANDSHAKE_TIMEOUT});
}


inline void TCPServer::closeHandshakes()
{
    for (const Handshake& handshake : handshakes_)
        close(handshake.fd);

    handshakes_.clear();
}


inline void TCPServer::configureClientSocket(int fd) const
{
    const int on = 1;
    const int idle = KEEPALIVE_IDLE_S;
    const int interval = KEEPALIVE_INTERVAL_S;
    const int count = KEEPALIVE_COUNT;

    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));

    timeval timeout{};
    timeout.tv_sec = SEND_TIMEOUT.count();
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    // Short commands and replies go out at once instead of waiting to be combined.
    if (noDelay_)
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
}


/*
 * Sleep for up to duration, returning early once the server is stopped.
 */
inline void TCPServer::waitWhileRunning(std::chrono::milliseconds duration)
{
    const auto deadline = std::chrono::steady_clock::now() + duration;

    while (running_)
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());

        if (left.count() <= 0)
            return;

        pollfd wake{wakeFd_, POLLIN, 0};
        poll(&wake, 1, static_cast<int>(left.count()));

        drainWake();
    }
}


/*
 * Single-client server: one client at a time, and the newest client wins.
 *
 * While a client is being served, new connections are watched too. One that completes its handshake
 * replaces the current client at once, instead of waiting behind a connection that may be half-open
 * (for example, a client restarted after a crash or a network blip). Used for the control and data ports.
 */


class SingleClientServer : public TCPServer
{
public:

    using TCPServer::TCPServer;

    int getClientFd() const;
    uint64_t getClientId() const;

protected:

    // Serve the connected client, returning when its connection should end. Wait with pollClient().
    virtual void mainLoop() = 0;

    struct ClientEvents
    {
        short client = 0;    // poll events on the client socket
        bool ended = false;  // the connection must end: hung up, failed, or replaced by a new client
    };

    // Wait up to timeoutMs for bytes or a hang-up on the client, a wake-up, or a new client.
    ClientEvents pollClient(short clientEvents, int timeoutMs);

    // The client socket is readable: whether that is bytes (true) or the client closing (false).
    bool clientSentBytes() const;

    // Log and report a protocol error by the current client. The caller then ends the connection.
    void protocolError(const std::string& what);

private:

    // A client that completed its handshake is about to be closed because a newer one replaced it: tell it
    // so (§3.5), unless the new one is the same client reconnecting. Its socket is still open.
    void replacing(int fd, uint64_t clientId, uint64_t newClientId);


    void serve() override;
    std::optional<NewClient> waitForClient();

    // Of the clients that completed their handshake together, the newest wins; the rest are closed.
    std::optional<NewClient> newest(std::vector<NewClient> clients);

    std::atomic<int> clientFd_{-1};
    std::atomic<uint64_t> clientId_{0};

    // Worker thread only: a new client, served as soon as the current one is closed.
    std::optional<NewClient> replacement_;
};


inline void SingleClientServer::replacing(int fd, uint64_t clientId, uint64_t newClientId)
{
    // The same client reconnecting: its old connection is most likely dead, and it isn't being replaced.
    if (clientId == newClientId)
        return;

    // Best effort, without waiting: the connection is closed straight after either way. On the data port
    // this falls between frames, as a frame is always written whole before the server looks for new clients.
    const std::string goodbye = protocol::encodeGoodbye(protocol::GoodbyeReason::Replaced, newClientId);
    const ssize_t sent = ::send(fd, goodbye.data(), goodbye.size(), MSG_NOSIGNAL | MSG_DONTWAIT);

    if (sent != static_cast<ssize_t>(goodbye.size()))
        std::cout << std::format("{} server: couldn't tell client 0x{:016X} it was replaced\n", getName(), clientId);
}


inline int SingleClientServer::getClientFd() const
{
    return clientFd_;
}


inline uint64_t SingleClientServer::getClientId() const
{
    return clientId_;
}


inline void SingleClientServer::serve()
{
    while (running_)
    {
        // A client that replaced the last one is served straight away; otherwise wait for one.
        std::optional<NewClient> client = std::exchange(replacement_, std::nullopt);

        if (!client)
            client = waitForClient();

        if (!client)
            continue;

        clientFd_ = client->fd;
        clientId_ = client->clientId;
        connected_ = true;

        // An error while serving this client ends its connection, not the server.
        try
        {
            mainLoop();
        }
        catch (const std::exception& e)
        {
            std::cerr << std::format("{} server: error serving client: {}\n", getName(), e.what());
        }
        catch (...)
        {
            std::cerr << std::format("{} server: unknown error serving client\n", getName());
        }

        connected_ = false;
        clientFd_ = -1;
        close(client->fd);

        std::cout << std::format("{} server: client 0x{:016X} disconnected\n", getName(), client->clientId);
    }

    // A client accepted just as the server stopped.
    if (replacement_)
    {
        close(replacement_->fd);
        replacement_.reset();
    }
}


/*
 * Wait up to 200 ms for a client to complete its handshake. Returns it, or nothing.
 */
inline std::optional<TCPServer::NewClient> SingleClientServer::waitForClient()
{
    std::vector<pollfd> fds{{wakeFd(), POLLIN, 0}};
    watchNewConnections(fds);

    if (poll(fds.data(), fds.size(), 200) < 0)
    {
        if (errno == EINTR)
            return std::nullopt;

        throw std::runtime_error(std::format("poll failed: {}", std::strerror(errno)));
    }

    if (fds[0].revents & POLLIN)
        drainWake();

    return newest(serviceNewConnections(fds, 1));
}


inline std::optional<TCPServer::NewClient> SingleClientServer::newest(std::vector<NewClient> clients)
{
    if (clients.empty())
        return std::nullopt;

    for (size_t i = 0; i + 1 < clients.size(); i++)
    {
        replacing(clients[i].fd, clients[i].clientId, clients.back().clientId);
        close(clients[i].fd);
        std::cout << std::format("{} server: client 0x{:016X} replaced by a newer connection before being served\n",
            getName(), clients[i].clientId);
    }

    return std::move(clients.back());
}


inline SingleClientServer::ClientEvents SingleClientServer::pollClient(short clientEvents, int timeoutMs)
{
    std::vector<pollfd> fds{
        {clientFd_, static_cast<short>(clientEvents | POLLRDHUP), 0},
        {wakeFd(), POLLIN, 0},
    };

    watchNewConnections(fds);

    ClientEvents events;

    if (poll(fds.data(), fds.size(), timeoutMs) < 0)
    {
        if (errno == EINTR)
            return events;

        throw std::runtime_error(std::format("poll failed: {}", std::strerror(errno)));
    }

    if (fds[1].revents & POLLIN)
        drainWake();

    // Newest client wins, once its handshake is complete.
    if (std::optional<NewClient> client = newest(serviceNewConnections(fds, 2)))
    {
        if (replacement_)
        {
            replacing(replacement_->fd, replacement_->clientId, client->clientId);
            close(replacement_->fd);
        }

        replacing(clientFd_, getClientId(), client->clientId);

        replacement_ = std::move(client);
        events.ended = true;

        std::cout << std::format("{} server: client 0x{:016X} replaced by client 0x{:016X}\n",
            getName(), getClientId(), replacement_->clientId);

        return events;
    }

    events.client = fds[0].revents;

    // A hang-up or error ends the connection. A half-close with bytes still to read waits until
    // they have been read.
    const bool failed = events.client & (POLLERR | POLLHUP | POLLNVAL);
    const bool closed = (events.client & POLLRDHUP) && !(events.client & POLLIN);

    if (failed || closed)
        events.ended = true;

    return events;
}


inline bool SingleClientServer::clientSentBytes() const
{
    char byte;

    return recv(getClientFd(), &byte, 1, MSG_PEEK | MSG_DONTWAIT) > 0;
}


inline void SingleClientServer::protocolError(const std::string& what)
{
    reportProblem(std::format("protocol error from client 0x{:016X}: {}; closing its connection", getClientId(), what));
}


/*
 * Control server: reads framed commands (protocol.md §4) and hands each one's reply, as a message, to
 * the response callback.
 *
 * Bytes are gathered in a buffer: one read may hold several commands or part of one, and each complete
 * command is handled in order. Every complete command gets exactly one reply.
 */


class ControlServer : public SingleClientServer
{
public:

    // What a capture did: if ok, the new frame's frame_seq; otherwise text says why not.
    struct CaptureResult
    {
        bool ok = false;
        std::string text;
        uint64_t frameSeq = 0;
    };

    explicit ControlServer(int port) : SingleClientServer(port, true, protocol::Role::Control, "Control") {}
    ~ControlServer() override;

    // Set before start(). The callbacks run on the worker thread; the values have already been checked
    // against protocol.md §4.2. A callback that throws gives an ERROR reply.
    void setStatusCallback(std::function<std::string()> callback);
    void setCaptureCallback(std::function<CaptureResult(uint64_t)> callback);
    void setExposureCallback(std::function<std::string(int64_t)> callback);
    void setGainCallback(std::function<std::string(float)> callback);

    // PREVIEW_START and PREVIEW_STOP: the text of the OK reply, once the switch is done; throw to refuse.
    void setPreviewStartCallback(std::function<std::string()> callback);
    void setPreviewStopCallback(std::function<std::string()> callback);

    void setResponseCallback(std::function<void(const protocol::Message&)> callback);

private:

    void mainLoop() override;

    // Handle every complete command at the front of received_. Returns false on a protocol error.
    bool handleCommands();
    protocol::Message reply(const protocol::ControlHeader& header, const std::string& payload);

    // Run a callback for an OK reply's text. If it throws, the reply is an ERROR instead.
    template <class Callback>
    static void runInto(protocol::Message& reply, const char* command, Callback&& callback);

    std::string received_;

    std::function<std::string()> statusCallback_ = [] { return std::string("No status callback set"); };

    std::function<CaptureResult(uint64_t)> captureCallback_ = [](uint64_t)
    {
        return CaptureResult{false, "No capture callback set"};
    };

    std::function<std::string(int64_t)> exposureCallback_ = [](int64_t)
    {
        return std::string("No exposure callback set");
    };

    std::function<std::string(float)> gainCallback_ = [](float)
    {
        return std::string("No gain callback set");
    };

    std::function<std::string()> previewStartCallback_ = []() -> std::string
    {
        throw std::runtime_error("No preview start callback set");
    };

    std::function<std::string()> previewStopCallback_ = []() -> std::string
    {
        throw std::runtime_error("No preview stop callback set");
    };

    std::function<void(const protocol::Message&)> responseCallback_ = [](const protocol::Message&) {};
};


inline ControlServer::~ControlServer()
{
    stop();
}


inline void ControlServer::setStatusCallback(std::function<std::string()> callback)
{
    statusCallback_ = std::move(callback);
}

inline void ControlServer::setCaptureCallback(std::function<CaptureResult(uint64_t)> callback)
{
    captureCallback_ = std::move(callback);
}

inline void ControlServer::setExposureCallback(std::function<std::string(int64_t)> callback)
{
    exposureCallback_ = std::move(callback);
}

inline void ControlServer::setGainCallback(std::function<std::string(float)> callback)
{
    gainCallback_ = std::move(callback);
}

inline void ControlServer::setPreviewStartCallback(std::function<std::string()> callback)
{
    previewStartCallback_ = std::move(callback);
}

inline void ControlServer::setPreviewStopCallback(std::function<std::string()> callback)
{
    previewStopCallback_ = std::move(callback);
}

inline void ControlServer::setResponseCallback(std::function<void(const protocol::Message&)> callback)
{
    responseCallback_ = std::move(callback);
}


inline void ControlServer::mainLoop()
{
    // Nothing carries over from the last client.
    received_.clear();

    while (running_)
    {
        const ClientEvents events = pollClient(POLLIN, 200);

        if (events.ended)
            break;

        if (!(events.client & POLLIN))
            continue;

        char bytes[8192];
        const ssize_t n = read(getClientFd(), bytes, sizeof(bytes));

        // The client closed the connection.
        if (n == 0)
            break;

        if (n < 0)
        {
            if (errno == EINTR || errno == EAGAIN)
                continue;

            throw std::runtime_error(std::format("read failed: {}", std::strerror(errno)));
        }

        received_.append(bytes, static_cast<size_t>(n));

        if (!handleCommands())
            break;
    }
}


inline bool ControlServer::handleCommands()
{
    using namespace protocol;

    while (received_.size() >= sizeof(ControlHeader))
    {
        const ControlHeader header = readStruct<ControlHeader>(received_);

        // A length over the limit means the stream can't be trusted: end the connection.
        if (header.length > MAX_CONTROL_PAYLOAD)
        {
            protocolError(std::format("a command with a {}-byte payload, over the {}-byte limit",
                header.length, MAX_CONTROL_PAYLOAD));
            return false;
        }

        // A partial command waits for more bytes.
        const size_t total = sizeof(ControlHeader) + header.length;

        if (received_.size() < total)
            break;

        const std::string payload = received_.substr(sizeof(ControlHeader), header.length);
        received_.erase(0, total);

        // Exactly one reply per command.
        const Message message = reply(header, payload);

        std::cout << std::format("{} server: request {} -> {}: {}\n",
            getName(), header.request_id, statusName(message.status), message.text);

        try
        {
            responseCallback_(message);
        }
        catch (const std::exception& e)
        {
            std::cerr << std::format("{} server: passing on a reply failed: {}\n", getName(), e.what());
        }
        catch (...)
        {
            std::cerr << std::format("{} server: passing on a reply failed\n", getName());
        }
    }

    return true;
}


/*
 * Check one command's payload against protocol.md §4.2, run its callback, and build its reply.
 */
inline protocol::Message ControlServer::reply(const protocol::ControlHeader& header, const std::string& payload)
{
    using namespace protocol;

    Message message;
    message.client_id = getClientId();
    message.request_id = header.request_id;
    message.status = MessageStatus::Ok;

    auto refuse = [&message](std::string text)
    {
        message.status = MessageStatus::Error;
        message.text = std::move(text);

        return message;
    };

    switch (header.type)
    {
    case static_cast<uint8_t>(ControlType::Status):
        if (!payload.empty())
            return refuse(std::format("STATUS takes no payload, got {} bytes", payload.size()));

        runInto(message, "STATUS", [&] { return statusCallback_(); });
        return message;

    case static_cast<uint8_t>(ControlType::Capture):
    {
        if (payload.size() != sizeof(uint64_t))
            return refuse(std::format("CAPTURE takes an 8-byte image_id, got {} bytes", payload.size()));

        const uint64_t image_id = readStruct<uint64_t>(payload);
        message.image_id = image_id;

        runInto(message, "CAPTURE", [&]
        {
            const CaptureResult result = captureCallback_(image_id);

            if (!result.ok)
                throw std::runtime_error(result.text);

            message.frame_seq = result.frameSeq;
            return result.text;
        });

        return message;
    }

    case static_cast<uint8_t>(ControlType::SetExposure):
    {
        if (payload.size() != sizeof(int64_t))
            return refuse(std::format("SET_EXPOSURE takes an 8-byte exposure, got {} bytes", payload.size()));

        const int64_t exposure = readStruct<int64_t>(payload);

        if (exposure < 1 || exposure > MAX_EXPOSURE_US)
            return refuse(std::format("exposure must be 1 to {} microseconds, got {}", MAX_EXPOSURE_US, exposure));

        runInto(message, "SET_EXPOSURE", [&] { return exposureCallback_(exposure); });
        return message;
    }

    case static_cast<uint8_t>(ControlType::SetGain):
    {
        if (payload.size() != sizeof(float))
            return refuse(std::format("SET_GAIN takes a 4-byte gain, got {} bytes", payload.size()));

        const float gain = readStruct<float>(payload);

        if (!std::isfinite(gain) || gain <= 0.0f)
            return refuse(std::format("gain must be finite and above 0, got {}", gain));

        runInto(message, "SET_GAIN", [&] { return gainCallback_(gain); });
        return message;
    }

    case static_cast<uint8_t>(ControlType::PreviewStart):
        if (!payload.empty())
            return refuse(std::format("PREVIEW_START takes no payload, got {} bytes", payload.size()));

        runInto(message, "PREVIEW_START", [&] { return previewStartCallback_(); });
        return message;

    case static_cast<uint8_t>(ControlType::PreviewStop):
        if (!payload.empty())
            return refuse(std::format("PREVIEW_STOP takes no payload, got {} bytes", payload.size()));

        runInto(message, "PREVIEW_STOP", [&] { return previewStopCallback_(); });
        return message;

    default:
        return refuse(std::format("unknown command type {}", header.type));
    }
}


template <class Callback>
void ControlServer::runInto(protocol::Message& reply, const char* command, Callback&& callback)
{
    try
    {
        reply.text = callback();
        return;
    }
    catch (const std::exception& e)
    {
        reply.text = e.what();
    }
    catch (...)
    {
        reply.text = std::format("{} failed", command);
    }

    // A callback that throws, or a capture that was refused: the reply is an ERROR, about no frame.
    reply.status = protocol::MessageStatus::Error;
    reply.frame_seq = 0;
}


/*
 * Frame send server: the data port (protocol.md §6). A single client is sent the frames in a
 * PendingFrames list, one at a time, oldest first, and acknowledges each one.
 *
 * Frames wait in the list while no client is connected. A frame is delivered, and released, only when
 * its DataAck arrives. If the connection ends before then, the frame goes back to Ready and is sent
 * again, from its start and with its attempt one higher, to the next client.
 *
 * The client sends nothing but one DataAck per frame. Bytes from it while no frame is waiting for an
 * acknowledgement, or an acknowledgement with the wrong magic number, are a protocol error and end the
 * connection.
 */


template <class Handle>
class FrameSendServer : public SingleClientServer
{
public:

    using Frames = PendingFrames<Handle>;
    using Frame = typename Frames::Frame;

    FrameSendServer(int port, Frames& frames, std::string name = "Unnamed")
        : SingleClientServer(port, false, protocol::Role::Data, std::move(name)), frames_(frames) {}

    ~FrameSendServer() override
    {
        stop();
    }

    // Any thread: a frame has become Ready, so the worker should look for something to send.
    void frameReady()
    {
        wake();
    }

    // Set before start(). Called on the worker thread for each frame acknowledged and released.
    void setDeliveredCallback(std::function<void(const Frame&)> callback)
    {
        deliveredCallback_ = std::move(callback);
    }

protected:

    // Worker thread: write one whole frame. Returns false if the connection has ended (a write
    // failed, or the client went). A failed write must end the connection, never be ignored.
    virtual bool sendFrame(const Frame& frame) = 0;

private:

    void mainLoop() override
    {
        // However the connection ends, a frame not yet acknowledged is sent again later.
        struct ResetInFlight
        {
            Frames& frames;

            ~ResetInFlight()
            {
                frames.resetInFlight();
            }
        } reset{frames_};

        while (running_)
        {

            // IDLE: nothing should have arrived from the client.
            if (!quietWhileIdle(0))
                return;

            // SENDING, then AWAIT_ACK, for the oldest Ready frame.
            if (const std::optional<Frame> frame = frames_.startSend())
            {
                if (!sendFrame(*frame) || !awaitAck())
                    return;

                if (const std::optional<Frame> delivered = frames_.release())
                    passOnDelivered(*delivered);

                continue;
            }

            // Nothing to send: wait for a frame to become Ready, a new client, or the connection to end.
            if (!quietWhileIdle(200))
                return;
        }
    }

    // Wait up to timeoutMs in IDLE. Returns false if the connection must end: it closed, was replaced,
    // or the client sent bytes with no frame waiting for an acknowledgement.
    bool quietWhileIdle(int timeoutMs)
    {
        const ClientEvents events = pollClient(POLLIN, timeoutMs);

        if (events.ended)
            return false;

        if (!(events.client & POLLIN))
            return true;

        if (clientSentBytes())
            protocolError("it sent bytes while no frame was waiting for an acknowledgement");

        return false;
    }

    // AWAIT_ACK: read the 4-byte DataAck, which may arrive in pieces. Returns true once a valid one has
    // arrived; false if the connection must end.
    bool awaitAck()
    {
        std::string ack;

        while (running_)
        {
            const ClientEvents events = pollClient(POLLIN, 200);

            if (events.ended)
                return false;

            if (!(events.client & POLLIN))
                continue;

            char bytes[sizeof(protocol::DataAck)];
            const ssize_t n = recv(getClientFd(), bytes, sizeof(bytes) - ack.size(), MSG_DONTWAIT);

            if (n == 0)
                return false;

            if (n < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                    continue;

                return false;
            }

            ack.append(bytes, static_cast<size_t>(n));

            if (ack.size() < sizeof(protocol::DataAck))
                continue;

            const uint32_t magic = protocol::readStruct<protocol::DataAck>(ack).magic;

            if (magic == protocol::ACK_MAGIC)
                return true;

            protocolError(std::format("its acknowledgement has the wrong magic number (0x{:08X})", magic));
            return false;
        }

        return false;
    }

    void passOnDelivered(const Frame& frame)
    {
        try
        {
            deliveredCallback_(frame);
        }
        catch (...)
        {
            std::cerr << std::format("{} server: passing on a delivered frame failed\n", getName());
        }
    }

    Frames& frames_;

    std::function<void(const Frame&)> deliveredCallback_ = [](const Frame&) {};
};


/*
 * Message server: every message goes to every connected client, in the same order (protocol.md §5).
 *
 * Up to MAX_CLIENTS listen at once. A new client whose Hello has the client_id of one already
 * connected replaces it; otherwise, beyond the limit, a new client closes the oldest. Each client has
 * its own queue and is written to without blocking, so a slow client never holds up the others.
 * A client is dropped, without affecting the others, if:
 *  - its queue grows past MAX_QUEUED_MESSAGES,
 *  - it has messages waiting but makes no progress for SEND_TIMEOUT,
 *  - a write to it fails, or
 *  - it closes, or sends anything: clients only listen, so bytes from one are a protocol error.
 * Messages are not kept for clients that aren't connected.
 */


class MessageServer : public TCPServer
{
public:

    static constexpr size_t MAX_CLIENTS = protocol::MAX_MESSAGE_CLIENTS;
    static constexpr size_t MAX_QUEUED_MESSAGES = protocol::MAX_QUEUED_MESSAGES;

    explicit MessageServer(int port) : TCPServer(port, true, protocol::Role::Message, "Message") {}

    ~MessageServer() override
    {
        stop();
    }

    // Any thread: queue a message for every connected client.
    void send(const protocol::Message& message);

    size_t clientCount() const;

    // Set before start(). Called on the worker thread for each new client; what it returns are the new
    // client's first messages, in order. It must not wait for a thread that may be calling send().
    void setGreeting(std::function<std::vector<protocol::Message>()> greeting);

private:

    struct Client
    {
        int fd;
        uint64_t clientId;
        std::deque<std::string> queue;
        size_t sent = 0;     // bytes of queue.front() already written
        bool overflowed = false;
        std::chrono::steady_clock::time_point lastProgress;
    };

    void serve() override;

    // Write to, or drop, each client. Returns the protocol problems found, to report once the lock is free.
    std::vector<std::string> serviceClients(const std::vector<pollfd>& fds);

    void addClient(const NewClient& client);
    void dropClient(size_t index, const std::string& reason);
    void closeAllClients();
    static bool writeQueued(Client& client);

    mutable std::mutex mutex_;
    std::vector<Client> clients_;   // oldest first. Fds are only used by the worker thread.
    std::atomic<size_t> clientCount_{0};

    std::function<std::vector<protocol::Message>()> greeting_ = [] { return std::vector<protocol::Message>{protocol::Message{}}; };
};


inline void MessageServer::setGreeting(std::function<std::vector<protocol::Message>()> greeting)
{
    greeting_ = std::move(greeting);
}


inline void MessageServer::send(const protocol::Message& message)
{
    const std::string bytes = protocol::encodeMessage(message);

    {
        std::lock_guard lock(mutex_);

        for (Client& client : clients_)
        {
            if (client.queue.size() >= MAX_QUEUED_MESSAGES)
            {
                client.overflowed = true;
                continue;
            }

            // The send timeout counts from when a client first has something waiting.
            if (client.queue.empty())
                client.lastProgress = std::chrono::steady_clock::now();

            client.queue.push_back(bytes);
        }
    }

    wake();
}


inline size_t MessageServer::clientCount() const
{
    return clientCount_;
}


inline void MessageServer::serve()
{
    std::vector<pollfd> fds;

    try
    {
        while (running_)
        {

            // Watch the wake-up; each client, for it closing and for room to write while it has
            // messages waiting; then the new connections.
            fds.clear();
            fds.push_back({wakeFd(), POLLIN, 0});

            {
                std::lock_guard lock(mutex_);

                for (const Client& client : clients_)
                {
                    const short writable = client.queue.empty() ? 0 : POLLOUT;
                    fds.push_back({client.fd, static_cast<short>(POLLIN | POLLRDHUP | writable), 0});
                }
            }

            const size_t newConnections = fds.size();
            watchNewConnections(fds);

            if (poll(fds.data(), fds.size(), 200) < 0)
            {
                if (errno == EINTR)
                    continue;

                throw std::runtime_error(std::format("poll failed: {}", std::strerror(errno)));
            }

            if (fds[0].revents & POLLIN)
                drainWake();

            // Problems are reported with the lock free: reporting sends a message, which takes it.
            for (const std::string& problem : serviceClients(fds))
                reportProblem(problem);

            for (const NewClient& client : serviceNewConnections(fds, newConnections))
                addClient(client);
        }
    }
    catch (...)
    {
        closeAllClients();
        throw;
    }

    closeAllClients();
}


/*
 * fds holds the poll results, with the clients from index 1 in the same order as clients_ (only this
 * thread adds or removes clients).
 */
inline std::vector<std::string> MessageServer::serviceClients(const std::vector<pollfd>& fds)
{
    std::vector<std::string> problems;

    std::lock_guard lock(mutex_);

    const auto now = std::chrono::steady_clock::now();

    // Backwards, so dropping a client doesn't move the ones still to be checked.
    for (size_t i = clients_.size(); i-- > 0;)
    {
        Client& client = clients_[i];
        const short events = fds[i + 1].revents;

        if (events & (POLLIN | POLLRDHUP | POLLERR | POLLHUP | POLLNVAL))
        {
            // Readable with bytes is a protocol error; otherwise it closed or failed.
            char byte;
            const bool sentBytes = (events & POLLIN) && recv(client.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) > 0;

            if (sentBytes)
            {
                problems.push_back(std::format(
                    "protocol error from client 0x{:016X}: it sent bytes, but message clients only listen; closing its connection",
                    client.clientId));

                dropClient(i, "protocol error");
            }
            else
            {
                dropClient(i, "closed the connection");
            }

            continue;
        }

        if (client.overflowed)
        {
            dropClient(i, "fell too far behind");
            continue;
        }

        if ((events & POLLOUT) && !writeQueued(client))
        {
            dropClient(i, "write failed");
            continue;
        }

        if (!client.queue.empty() && now - client.lastProgress > SEND_TIMEOUT)
            dropClient(i, "stopped reading");
    }

    return problems;
}


inline void MessageServer::addClient(const NewClient& client)
{
    // Before taking the lock: the greeting may need a lock of its own that another thread holds while
    // it calls send().
    std::vector<std::string> greeting;

    try
    {
        for (const protocol::Message& message : greeting_())
            greeting.push_back(protocol::encodeMessage(message));
    }
    catch (...)
    {
        std::cerr << std::format("{} server: greeting for a new client failed\n", getName());
    }

    std::lock_guard lock(mutex_);

    // The same client reconnecting before its old connection was noticed to be dead.
    for (size_t i = 0; i < clients_.size(); i++)
    {
        if (clients_[i].clientId == client.clientId)
        {
            dropClient(i, "replaced by a new connection from the same client");
            break;
        }
    }

    if (clients_.size() >= MAX_CLIENTS)
        dropClient(0, "replaced by a new connection (client limit reached)");

    clients_.push_back(Client{client.fd, client.clientId});

    // Its first messages: sent before anything queued from now on.
    if (!greeting.empty())
    {
        for (std::string& message : greeting)
            clients_.back().queue.push_back(std::move(message));

        clients_.back().lastProgress = std::chrono::steady_clock::now();
    }

    clientCount_ = clients_.size();
    connected_ = true;
}


// Call with mutex_ held.
inline void MessageServer::dropClient(size_t index, const std::string& reason)
{
    std::cout << std::format("{} server: client 0x{:016X} dropped: {}\n", getName(), clients_[index].clientId, reason);

    close(clients_[index].fd);
    clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(index));

    clientCount_ = clients_.size();
    connected_ = !clients_.empty();
}


inline void MessageServer::closeAllClients()
{
    std::lock_guard lock(mutex_);

    for (const Client& client : clients_)
        close(client.fd);

    clients_.clear();

    clientCount_ = 0;
    connected_ = false;
}


/*
 * Write as much of the client's queue as its socket takes without blocking. Returns false if a
 * write failed.
 */
inline bool MessageServer::writeQueued(Client& client)
{
    while (!client.queue.empty())
    {
        const std::string& front = client.queue.front();

        const ssize_t n = ::send(client.fd, front.data() + client.sent, front.size() - client.sent,
                                 MSG_NOSIGNAL | MSG_DONTWAIT);

        if (n < 0)
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;

        client.sent += static_cast<size_t>(n);
        client.lastProgress = std::chrono::steady_clock::now();

        if (client.sent == front.size())
        {
            client.queue.pop_front();
            client.sent = 0;
        }
    }

    return true;
}


#endif //SERVER_SERVERS_H
