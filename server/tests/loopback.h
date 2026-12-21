//
// Loopback helpers for the server tests: a free port, a client that connects to it, and waiting
// for a condition to become true.
//

#ifndef SERVER_TESTS_LOOPBACK_H
#define SERVER_TESTS_LOOPBACK_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <string>
#include <thread>

#include "check.h"


// Time allowed for connecting, and for each read, before a test fails.
constexpr auto LOOPBACK_TIMEOUT = std::chrono::seconds(2);


inline sockaddr_in loopback_address(int port)
{
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    return addr;
}


// A port nothing is listening on: bind to port 0, see which port the system chose, and release it.
inline int free_port()
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);

    sockaddr_in addr = loopback_address(0);
    CHECK(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    socklen_t length = sizeof(addr);
    CHECK(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &length) == 0);

    close(fd);

    return ntohs(addr.sin_port);
}


// Poll condition until it is true or the timeout passes. Returns whether it became true.
inline bool eventually(const std::function<bool()>& condition,
                       std::chrono::milliseconds timeout = LOOPBACK_TIMEOUT)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while (!condition())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return true;
}


class Client
{
public:

    Client() = default;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    ~Client()
    {
        close();
    }

    void close()
    {
        if (fd_ >= 0)
            ::close(fd_);

        fd_ = -1;
    }

    // The server binds in its own thread, so keep trying until it is listening.
    void connect(int port)
    {
        const auto deadline = std::chrono::steady_clock::now() + LOOPBACK_TIMEOUT;
        const sockaddr_in addr = loopback_address(port);

        while (true)
        {
            fd_ = socket(AF_INET, SOCK_STREAM, 0);
            CHECK(fd_ >= 0);

            if (::connect(fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0)
                break;

            close();

            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        // Reads give up after the timeout rather than hanging the test run.
        timeval timeout{};
        timeout.tv_sec = std::chrono::duration_cast<std::chrono::seconds>(LOOPBACK_TIMEOUT).count();
        CHECK(setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    }

    void send(const std::string& bytes)
    {
        CHECK(::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(bytes.size()));
    }

    std::string read_exactly(size_t count)
    {
        std::string received(count, '\0');
        size_t total = 0;

        while (total < count)
        {
            ssize_t n = recv(fd_, received.data() + total, count - total, 0);

            if (n == 0)
                check::fail(__FILE__, __LINE__, "connection closed by the server");

            if (n < 0)
                check::fail(__FILE__, __LINE__, std::format("recv failed: {}", std::strerror(errno)));

            total += static_cast<size_t>(n);
        }

        return received;
    }

    // Read and discard until the server closes the connection. Returns false if it is still open
    // after the timeout.
    bool wait_closed(std::chrono::milliseconds timeout = LOOPBACK_TIMEOUT)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        char discard[65536];

        while (std::chrono::steady_clock::now() < deadline)
        {
            ssize_t n = recv(fd_, discard, sizeof(discard), 0);

            if (n == 0 || (n < 0 && errno == ECONNRESET))
                return true;

            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                return true;
        }

        return false;
    }

private:

    int fd_ = -1;
};


#endif //SERVER_TESTS_LOOPBACK_H
