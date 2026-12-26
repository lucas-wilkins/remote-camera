//
// The preview port (protocol.md §7): live JPEG frames for up to MAX_PREVIEW_CLIENTS viewers.
//

#ifndef SERVER_PREVIEW_SERVER_H
#define SERVER_PREVIEW_SERVER_H

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "protocol.h"
#include "servers.h"


/*
 * Preview server
 *
 * Newest frame wins. The server keeps only the newest frame it has been given. Each viewer is sent
 * whatever is newest whenever its socket can take another frame, so a slow viewer skips frames and is
 * never sent an old one. A frame already being written to a viewer is always finished first.
 *
 * Like the message server, one worker thread writes to every viewer without blocking, so a viewer that
 * stops reading holds up no one else. A viewer is dropped when:
 *  - it has had a frame part written for SEND_TIMEOUT without taking any more of it;
 *  - it closes, or sends anything: viewers only listen, so bytes from one are a protocol error;
 *  - the same client_id connects again, or MAX_CLIENTS are already connected and a new one arrives
 *    (the oldest is dropped).
 *
 * A new viewer starts with the next frame given after it connects, so it is never sent one left over
 * from an earlier preview.
 */


// What goes into a preview frame's header, apart from the magic number, format and length.
struct PreviewFrameInfo
{
    uint64_t previewSeq = 0;
    uint64_t timestamp = 0;   // wall clock, ns, 0 if unknown
    int64_t exposure = 0;     // us actually used, 0 if unknown
    float gain = 0.0f;        // analogue gain actually used, 0 if unknown
    uint32_t width = 0;
    uint32_t height = 0;
};


class PreviewServer : public TCPServer
{
public:

    static constexpr size_t MAX_CLIENTS = protocol::MAX_PREVIEW_CLIENTS;

    explicit PreviewServer(int port) : TCPServer(port, true, protocol::Role::Preview, "Preview") {}

    ~PreviewServer() override
    {
        stop();
    }

    // Any thread: make this frame the newest, to be sent to every viewer as soon as it can take it. The
    // bytes are copied.
    void publish(const PreviewFrameInfo& info, std::span<const uint8_t> jpeg);

    // Any thread: there is no newest frame any more, as when the preview stops. Frames already part
    // written are finished.
    void clear();

    size_t clientCount() const;

private:

    struct Client
    {
        int fd = -1;
        uint64_t clientId = 0;

        std::shared_ptr<const std::string> sending;   // the frame being written, if any
        size_t sent = 0;                              // bytes of it already written
        uint64_t generation = 0;                      // the newest frame's generation when it was taken
        std::chrono::steady_clock::time_point lastProgress;
    };

    void serve() override;

    // Write to, or drop, each viewer. Returns the protocol problems found, to report once the lock is free.
    std::vector<std::string> serviceClients(const std::vector<pollfd>& fds);

    // Call with mutex_ held.
    bool wantsToWrite(const Client& client) const;
    bool writeFrames(Client& client);

    void addClient(const NewClient& client);
    void dropClient(size_t index, const std::string& reason);
    void closeAllClients();

    mutable std::mutex mutex_;
    std::vector<Client> clients_;   // oldest first. Fds are only used by the worker thread.
    std::atomic<size_t> clientCount_{0};

    // The newest frame, header and JPEG, and a number that goes up with each one given.
    std::shared_ptr<const std::string> newest_;
    uint64_t newestGeneration_ = 0;
};


inline void PreviewServer::publish(const PreviewFrameInfo& info, std::span<const uint8_t> jpeg)
{
    const protocol::PreviewHeader header{
        protocol::PREVIEW_MAGIC,
        info.previewSeq,
        info.timestamp,
        info.exposure,
        info.gain,
        info.width,
        info.height,
        protocol::JPEG_FOURCC,
        static_cast<uint32_t>(jpeg.size()),
    };

    std::string bytes = protocol::bytesOf(header);
    bytes.append(reinterpret_cast<const char*>(jpeg.data()), jpeg.size());

    auto frame = std::make_shared<const std::string>(std::move(bytes));

    {
        std::lock_guard lock(mutex_);

        newest_ = std::move(frame);
        newestGeneration_++;
    }

    wake();
}


inline void PreviewServer::clear()
{
    std::lock_guard lock(mutex_);

    newest_.reset();
}


inline size_t PreviewServer::clientCount() const
{
    return clientCount_;
}


inline void PreviewServer::serve()
{
    std::vector<pollfd> fds;

    try
    {
        while (running_)
        {

            // Watch the wake-up; each viewer, for it closing and for room to write while it has a frame
            // to send; then the new connections.
            fds.clear();
            fds.push_back({wakeFd(), POLLIN, 0});

            {
                std::lock_guard lock(mutex_);

                for (const Client& client : clients_)
                {
                    const short writable = wantsToWrite(client) ? POLLOUT : 0;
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

            // Problems are reported with the lock free.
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
 * fds holds the poll results, with the viewers from index 1 in the same order as clients_ (only this
 * thread adds or removes viewers).
 */
inline std::vector<std::string> PreviewServer::serviceClients(const std::vector<pollfd>& fds)
{
    std::vector<std::string> problems;

    std::lock_guard lock(mutex_);

    const auto now = std::chrono::steady_clock::now();

    // Backwards, so dropping a viewer doesn't move the ones still to be checked.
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
                    "protocol error from client 0x{:016X}: it sent bytes, but preview clients only listen; closing its connection",
                    client.clientId));

                dropClient(i, "protocol error");
            }
            else
            {
                dropClient(i, "closed the connection");
            }

            continue;
        }

        if ((events & POLLOUT) && !writeFrames(client))
        {
            dropClient(i, "write failed");
            continue;
        }

        if (client.sending && now - client.lastProgress > SEND_TIMEOUT)
            dropClient(i, "stopped reading");
    }

    return problems;
}


// Call with mutex_ held.
inline bool PreviewServer::wantsToWrite(const Client& client) const
{
    return client.sending || (newest_ && newestGeneration_ > client.generation);
}


/*
 * Finish the frame being written, then go on with the newest if there is a newer one, for as long as
 * the socket takes bytes without blocking. Returns false if a write failed. Call with mutex_ held.
 */
inline bool PreviewServer::writeFrames(Client& client)
{
    while (true)
    {
        if (!client.sending)
        {
            if (!newest_ || newestGeneration_ <= client.generation)
                return true;

            client.sending = newest_;
            client.sent = 0;
            client.generation = newestGeneration_;
            client.lastProgress = std::chrono::steady_clock::now();
        }

        const std::string& frame = *client.sending;

        const ssize_t n = ::send(client.fd, frame.data() + client.sent, frame.size() - client.sent,
                                 MSG_NOSIGNAL | MSG_DONTWAIT);

        if (n < 0)
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;

        client.sent += static_cast<size_t>(n);
        client.lastProgress = std::chrono::steady_clock::now();

        if (client.sent == frame.size())
        {
            client.sending.reset();
            client.sent = 0;
        }
    }
}


inline void PreviewServer::addClient(const NewClient& client)
{
    std::lock_guard lock(mutex_);

    // The same viewer reconnecting before its old connection was noticed to be dead.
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

    // It starts with the next frame given, not the one already here.
    Client added;
    added.fd = client.fd;
    added.clientId = client.clientId;
    added.generation = newestGeneration_;

    clients_.push_back(std::move(added));

    clientCount_ = clients_.size();
    connected_ = true;
}


// Call with mutex_ held.
inline void PreviewServer::dropClient(size_t index, const std::string& reason)
{
    std::cout << std::format("{} server: client 0x{:016X} dropped: {}\n", getName(), clients_[index].clientId, reason);

    close(clients_[index].fd);
    clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(index));

    clientCount_ = clients_.size();
    connected_ = !clients_.empty();
}


inline void PreviewServer::closeAllClients()
{
    std::lock_guard lock(mutex_);

    for (const Client& client : clients_)
        close(client.fd);

    clients_.clear();

    clientCount_ = 0;
    connected_ = false;
}


#endif //SERVER_PREVIEW_SERVER_H
