//
// Created by lucas on 26/06/2026.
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
#include <syncstream>
#include <thread>
#include <utility>
#include <vector>

#include "constants.h"
#include "pending_frames.h"
#include "rc_utils.h"


/*
 * TCP server base class
 *
 * Owns the listening port and the worker thread. The worker opens the port and calls serve(),
 * which subclasses implement. Anything that escapes serve() is logged, and the port is opened again.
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
    TCPServer(int port, bool noDelay, std::string name = "Unnamed");
    virtual ~TCPServer();

    TCPServer(const TCPServer&) = delete;
    TCPServer& operator=(const TCPServer&) = delete;

    void start();
    void stop();

    bool connected() const;
    int getPort() const;
    const std::string& getName() const;

    // Client socket settings: a dead peer is noticed after about 5 + 2 * 3 = 11 s without traffic,
    // and a client that stops reading makes a blocked write fail after the send timeout.
    static constexpr int KEEPALIVE_IDLE_S = 5;
    static constexpr int KEEPALIVE_INTERVAL_S = 2;
    static constexpr int KEEPALIVE_COUNT = 3;
    static constexpr std::chrono::seconds SEND_TIMEOUT{5};

protected:

    // Runs on the worker thread while the port is open, and returns once running_ is false.
    virtual void serve(int listen_fd) = 0;

    // Any thread: make the worker's poll() return.
    void wake();

    // Worker thread only.
    void drainWake();
    int acceptClient(int listen_fd);
    int wakeFd() const;
    void waitWhileRunning(std::chrono::milliseconds duration);

    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};

private:

    void run();
    int openListeningSocket();
    void configureClientSocket(int fd) const;

    int port_;
    bool noDelay_;
    std::string name_;
    int wakeFd_;

    std::thread worker_;
};


inline TCPServer::TCPServer(int port, bool noDelay, std::string name)
    : port_(port), noDelay_(noDelay), name_(std::move(name))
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
        int listen_fd = -1;

        try
        {
            listen_fd = openListeningSocket();

            if (listen_fd >= 0)
            {
                std::osyncstream(std::cout) << std::format("{} server: listening on port {}\n", name_, port_);
                serve(listen_fd);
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

        // Close the listening socket however serve() ended, so the port can be bound again.
        if (listen_fd >= 0)
            close(listen_fd);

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


/*
 * Accept a waiting client and apply the client socket settings. Returns -1 on failure.
 */
inline int TCPServer::acceptClient(int listen_fd)
{
    sockaddr_in address{};
    socklen_t length = sizeof(address);

    int fd = accept4(listen_fd, (sockaddr*)&address, &length, SOCK_CLOEXEC);

    if (fd < 0)
    {
        std::cerr << std::format("{} server: accept failed ({})\n", name_, std::strerror(errno));

        // A failure that repeats (for example, out of file descriptors) must not spin the worker.
        waitWhileRunning(std::chrono::milliseconds(100));
        return -1;
    }

    configureClientSocket(fd);

    char text[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text));

    std::cout << std::format("{} server: client connected from {}:{}\n", name_, text, ntohs(address.sin_port));

    return fd;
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
 * While a client is being served, the listening socket is watched too. A new connection replaces
 * the current one at once, instead of waiting behind a connection that may be half-open (for
 * example, a client restarted after a crash or a network blip). Used for the control and data ports.
 */


class SingleClientServer : public TCPServer
{
public:

    using TCPServer::TCPServer;

    int getClientFd() const;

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

private:

    void serve(int listen_fd) override;
    int waitForClient();

    std::atomic<int> clientFd_{-1};

    // Worker thread only.
    int listenFd_ = -1;
    int replacement_ = -1;   // a newly accepted client, served as soon as the current one is closed
};


inline int SingleClientServer::getClientFd() const
{
    return clientFd_;
}


inline void SingleClientServer::serve(int listen_fd)
{
    listenFd_ = listen_fd;

    while (running_)
    {
        // A client that replaced the last one is served straight away; otherwise wait for one.
        int fd = std::exchange(replacement_, -1);

        if (fd < 0)
            fd = waitForClient();

        if (fd < 0)
            continue;

        clientFd_ = fd;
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
        close(fd);

        std::cout << std::format("{} server: client disconnected\n", getName());
    }

    // A client accepted just as the server stopped.
    if (replacement_ >= 0)
    {
        close(replacement_);
        replacement_ = -1;
    }
}


/*
 * Wait up to 200 ms for a client. Returns its socket, or -1 if none arrived.
 */
inline int SingleClientServer::waitForClient()
{
    pollfd fds[2] = {
        {listenFd_, POLLIN, 0},
        {wakeFd(), POLLIN, 0},
    };

    if (poll(fds, 2, 200) < 0)
    {
        if (errno == EINTR)
            return -1;

        throw std::runtime_error(std::format("poll failed: {}", std::strerror(errno)));
    }

    if (fds[1].revents & POLLIN)
        drainWake();

    if (fds[0].revents & POLLIN)
        return acceptClient(listenFd_);

    return -1;
}


inline SingleClientServer::ClientEvents SingleClientServer::pollClient(short clientEvents, int timeoutMs)
{
    pollfd fds[3] = {
        {clientFd_, static_cast<short>(clientEvents | POLLRDHUP), 0},
        {wakeFd(), POLLIN, 0},
        {listenFd_, POLLIN, 0},
    };

    ClientEvents events;

    if (poll(fds, 3, timeoutMs) < 0)
    {
        if (errno == EINTR)
            return events;

        throw std::runtime_error(std::format("poll failed: {}", std::strerror(errno)));
    }

    if (fds[1].revents & POLLIN)
        drainWake();

    // Newest client wins.
    if (fds[2].revents & POLLIN)
    {
        const int fd = acceptClient(listenFd_);

        if (fd >= 0)
        {
            if (replacement_ >= 0)
                close(replacement_);

            replacement_ = fd;
            events.ended = true;

            std::cout << std::format("{} server: client replaced by the new connection\n", getName());
            return events;
        }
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


/*
 * Control Server
 */


class ControlServer : public SingleClientServer
{
public:

    explicit ControlServer(int port) : SingleClientServer(port, true, "Control") {}
    ~ControlServer() override;

    void setExposureCallback(std::function<std::string(int64_t)> callback);
    void setGainCallback(std::function<std::string(float)> callback);
    void setCaptureCallback(std::function<std::string(uint64_t)> callback);
    void setStatusCallback(std::function<std::string()> callback);
    void setResponseCallback(std::function<void(std::string)> callback);

private:

    void mainLoop() override;
    void handleCommand(ssize_t n);

    template <class Callback>
    static std::string replyFrom(const char* command, Callback&& callback);

    char buffer[1024];

    std::function<std::string(long)> exposureCallback_ = [](int64_t exposure)
    {
        return std::format("No exposure callback set (attempted to set to {})", exposure);
    };

    std::function<std::string(float)> gainCallback_ = [](float gain)
    {
        return std::format("No gain callback set (attempted to set to {})", gain);
    };

    std::function<std::string(uint64_t)> captureCallback_ = [](uint64_t cookie)
    {
        return "No capture callback set";
    };

    std::function<std::string()> statusCallback_ = []
    {
        return "No status callback set";
    };

    std::function<void(std::string)> responseCallback_ = [](std::string msg)
    {
        return;
    };
};


inline ControlServer::~ControlServer()
{
    stop();
}


/*
 * Run a command's callback. If it throws, the reply is an error instead, and the server carries on.
 */
template <class Callback>
std::string ControlServer::replyFrom(const char* command, Callback&& callback)
{
    try
    {
        return callback();
    }
    catch (const std::exception& e)
    {
        return std::format("ERROR: {} failed: {}", command, e.what());
    }
    catch (...)
    {
        return std::format("ERROR: {} failed", command);
    }
}


inline void ControlServer::setExposureCallback(std::function<std::string(int64_t)> callback)
{
    exposureCallback_ = callback;
}

inline void ControlServer::setGainCallback(std::function<std::string(float)> callback)
{
    gainCallback_ = callback;
}

inline void ControlServer::setCaptureCallback(std::function<std::string(uint64_t)> callback)
{
    captureCallback_ = callback;
}

inline void ControlServer::setStatusCallback(std::function<std::string()> callback)
{
    statusCallback_ = callback;
}

inline void ControlServer::setResponseCallback(std::function<void(std::string)> callback)
{
    responseCallback_ = callback;
}


inline void ControlServer::mainLoop()
{
    while (running_)
    {
        const ClientEvents events = pollClient(POLLIN, 200);

        if (events.ended)
            break;

        if (!(events.client & POLLIN))
            continue;

        const ssize_t n = read(getClientFd(), buffer, sizeof(buffer));

        // The client closed the connection.
        if (n == 0)
            break;

        if (n < 0)
        {
            if (errno == EINTR || errno == EAGAIN)
                continue;

            throw std::runtime_error(std::format("read failed: {}", std::strerror(errno)));
        }

        handleCommand(n);
    }

    std::cout << "ControlServer mainLoop exited" << std::endl;
}


/*
 * Decode the command in the first n bytes of buffer, run it, and pass the reply on.
 */
inline void ControlServer::handleCommand(ssize_t n)
{
    int message_type = buffer[0];

    std::string response;

    switch (message_type)
    {
    case ControlMessageType::STATUS:
        response = replyFrom("STATUS", [&] { return statusCallback_(); });
        break;

    case ControlMessageType::CAPTURE:
        if (n == 9)
        {
            uint64_t value = 0;
            std::memcpy(&value, &buffer[1], sizeof(value));
            response = replyFrom("CAPTURE", [&] { return captureCallback_(value); });
        } else
        {
            response = "Malformed capture id, expected 8 bytes";
        }
        break;

    case ControlMessageType::SET_EXPOSURE:
        if (n == 9)
        {
            int64_t value = 0;
            std::memcpy(&value, &buffer[1], sizeof(value));
            response = replyFrom("SET_EXPOSURE", [&] { return exposureCallback_(value); });
        } else
        {
            response = "Malformed exposure time, expected 8 bytes";
        }
        break;

    case ControlMessageType::SET_GAIN:
        if (n == 5)
        {
            float value = 0;
            std::memcpy(&value, &buffer[1], sizeof(value));
            response = replyFrom("SET_GAIN", [&] { return gainCallback_(value); });
        } else
        {
            response = "Malformed gain, expected 5 bytes";
        }
        break;

    default:
        response = "Unknown Command";
    }

    std::cout << response << std::endl;

    // A failure to pass the reply on is logged; the control connection carries on.
    try
    {
        responseCallback_(response);
    }
    catch (const std::exception& e)
    {
        std::cerr << "Error passing on reply: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Error passing on reply: unknown exception" << std::endl;
    }
}


/*
 * Frame send server: the data port. A single client is sent the frames in a PendingFrames list,
 * one at a time, oldest first.
 *
 * Frames wait in the list while no client is connected. A frame is delivered once it has been fully
 * written (acknowledgements arrive in stage 8); if the connection ends part way through, the frame
 * goes back to Ready and is sent again, from its start, to the next client. Nothing is expected from
 * the client yet, so bytes from it end the connection: it closed or broke protocol.
 */


template <class Handle>
class FrameSendServer : public SingleClientServer
{
public:

    using Frames = PendingFrames<Handle>;
    using Frame = typename Frames::Frame;

    FrameSendServer(int port, Frames& frames, std::string name = "Unnamed")
        : SingleClientServer(port, false, std::move(name)), frames_(frames) {}

    ~FrameSendServer() override
    {
        stop();
    }

    // Any thread: a frame has become Ready, so the worker should look for something to send.
    void frameReady()
    {
        wake();
    }

protected:

    // Worker thread: write one whole frame. Returns false if the connection has ended (a write
    // failed, or the client went). A failed write must end the connection, never be ignored.
    virtual bool sendFrame(const Frame& frame) = 0;

private:

    void mainLoop() override
    {
        // However the connection ends, a frame cut off part way is sent again later.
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

            // Send every Ready frame, one at a time, oldest first.
            while (running_)
            {
                const std::optional<Frame> frame = frames_.startSend();

                if (!frame)
                    break;

                if (!sendFrame(*frame))
                    return;

                frames_.release();
            }

            // Wait for a frame to become Ready, or for the connection to end.
            const ClientEvents events = pollClient(POLLIN, 200);

            if (events.ended || (events.client & POLLIN))
                return;
        }
    }

    Frames& frames_;
};


/*
 * Message server: every message goes to every connected client, in the same order.
 *
 * Up to MAX_CLIENTS listen at once; a new connection beyond that closes the oldest. Each client has
 * its own queue and is written to without blocking, so a slow client never holds up the others.
 * A client is dropped, without affecting the others, if:
 *  - its queue grows past MAX_QUEUED_MESSAGES,
 *  - it has messages waiting but makes no progress for SEND_TIMEOUT,
 *  - a write to it fails, or
 *  - it sends anything: clients only listen, so readable means it closed or broke protocol.
 * Messages are not kept for clients that aren't connected.
 */


class MessageServer : public TCPServer
{
public:

    static constexpr size_t MAX_CLIENTS = 8;
    static constexpr size_t MAX_QUEUED_MESSAGES = 1000;

    explicit MessageServer(int port) : TCPServer(port, true, "Message") {}

    ~MessageServer() override
    {
        stop();
    }

    // Any thread: queue a message for every connected client.
    void send(std::string message);

    size_t clientCount() const;

    // Set before start(). Called on the worker thread for each new client; if it returns text, that is
    // sent to the new client first. It must not wait for a thread that may be calling send().
    void setGreeting(std::function<std::string()> greeting);

private:

    struct Client
    {
        int fd;
        std::deque<std::string> queue;
        size_t sent = 0;     // bytes of queue.front() already written
        bool overflowed = false;
        std::chrono::steady_clock::time_point lastProgress;
    };

    void serve(int listen_fd) override;
    void serviceClients(const std::vector<pollfd>& fds);
    void addClient(int fd);
    void dropClient(size_t index, const char* reason);
    void closeAllClients();
    static bool writeQueued(Client& client);

    std::mutex mutex_;
    std::vector<Client> clients_;   // oldest first. Fds are only used by the worker thread.
    std::atomic<size_t> clientCount_{0};

    std::function<std::string()> greeting_ = [] { return std::string(); };
};


inline void MessageServer::setGreeting(std::function<std::string()> greeting)
{
    greeting_ = std::move(greeting);
}


inline void MessageServer::send(std::string message)
{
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

            client.queue.push_back(message);
        }
    }

    wake();
}


inline size_t MessageServer::clientCount() const
{
    return clientCount_;
}


inline void MessageServer::serve(int listen_fd)
{
    std::vector<pollfd> fds;

    try
    {
        while (running_)
        {
            // Watch the listening socket, the wake-up, and each client: for it closing, and for
            // room to write while it has messages waiting.
            fds.clear();
            fds.push_back({listen_fd, POLLIN, 0});
            fds.push_back({wakeFd(), POLLIN, 0});

            {
                std::lock_guard lock(mutex_);

                for (const Client& client : clients_)
                {
                    const short writable = client.queue.empty() ? 0 : POLLOUT;
                    fds.push_back({client.fd, static_cast<short>(POLLIN | POLLRDHUP | writable), 0});
                }
            }

            if (poll(fds.data(), fds.size(), 200) < 0)
            {
                if (errno == EINTR)
                    continue;

                throw std::runtime_error(std::format("poll failed: {}", std::strerror(errno)));
            }

            if (fds[1].revents & POLLIN)
                drainWake();

            serviceClients(fds);

            if (fds[0].revents & POLLIN)
            {
                const int fd = acceptClient(listen_fd);

                if (fd >= 0)
                    addClient(fd);
            }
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
 * Write to, or drop, each client. fds holds the poll results, with the clients from index 2 in the
 * same order as clients_ (only this thread adds or removes clients).
 */
inline void MessageServer::serviceClients(const std::vector<pollfd>& fds)
{
    std::lock_guard lock(mutex_);

    const auto now = std::chrono::steady_clock::now();

    // Backwards, so dropping a client doesn't move the ones still to be checked.
    for (size_t i = clients_.size(); i-- > 0;)
    {
        Client& client = clients_[i];
        const short events = fds[i + 2].revents;

        if (events & (POLLIN | POLLRDHUP | POLLERR | POLLHUP | POLLNVAL))
        {
            dropClient(i, "closed the connection");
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
}


inline void MessageServer::addClient(int fd)
{
    // Before taking the lock: the greeting may need a lock of its own that another thread holds while
    // it calls send().
    std::string greeting;

    try
    {
        greeting = greeting_();
    }
    catch (...)
    {
        std::cerr << std::format("{} server: greeting for a new client failed\n", getName());
    }

    std::lock_guard lock(mutex_);

    if (clients_.size() >= MAX_CLIENTS)
        dropClient(0, "replaced by a new connection (client limit reached)");

    clients_.push_back(Client{fd});

    if (!greeting.empty())
    {
        clients_.back().queue.push_back(std::move(greeting));
        clients_.back().lastProgress = std::chrono::steady_clock::now();
    }

    clientCount_ = clients_.size();
    connected_ = true;
}


// Call with mutex_ held.
inline void MessageServer::dropClient(size_t index, const char* reason)
{
    std::cout << std::format("{} server: message client dropped: {}\n", getName(), reason);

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
