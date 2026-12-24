//
// Created by lucas on 01/07/2026.
//

#include "rc_utils.h"

#include <chrono>
#include <iostream>
#include <span>
#include <string>
#include <cerrno>
#include <cstring>
#include <format>
#include <sys/socket.h>
#include <unistd.h>
#include <stdexcept>

/*
 * Helper functions for writing over TCP. They use send() with MSG_NOSIGNAL, so writing to a
 * connection the client has closed throws an error instead of raising SIGPIPE.
 */
void write_all(int sock_fd, const std::string& msg)
{
    size_t total_sent = 0;

    while (total_sent < msg.size())
    {
        ssize_t n = send(
            sock_fd,
            msg.data() + total_sent,
            msg.size() - total_sent,
            MSG_NOSIGNAL);

        if (n < 0)
        {
            throw std::runtime_error(std::format("write failed: {}", std::strerror(errno)));
        }

        total_sent += static_cast<size_t>(n);
    }
}

void write_all_bytes(int sock_fd, std::span<const std::byte> data)
{
    size_t total_sent = 0;

    while (total_sent < data.size())
    {
        // auto start = std::chrono::steady_clock::now();

        ssize_t n = send(
            sock_fd,
            data.data() + total_sent,
            data.size() - total_sent,
            MSG_NOSIGNAL);

        if (n < 0)
            throw std::runtime_error(std::format("write failed: {}", std::strerror(errno)));

        // auto elapsed =
        //     std::chrono::duration_cast<std::chrono::milliseconds>(
        //         std::chrono::steady_clock::now() - start);
        //
        // if (elapsed.count() > 10)
        //     std::cerr << "write blocked: "
        //               << elapsed.count()
        //               << " ms\n";

        total_sent += static_cast<size_t>(n);
    }
}