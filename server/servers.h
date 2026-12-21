//
// Created by lucas on 26/06/2026.
//

#ifndef SERVER_SERVERS_H
#define SERVER_SERVERS_H

#include <atomic>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <stdexcept>
#include <iostream>
#include <thread>
#include <cstring>
#include <unistd.h>
#include <arpa/inet.h>
#include <format>
#include <syncstream>
#include <poll.h>
#include <functional>
#include <queue>
#include <string>
#include <netinet/in.h>
#include <sys/socket.h>
#include <cerrno>
#include <chrono>

#include "constants.h"
#include "rc_utils.h"


/*
 * TCP server base class
 *
 * Each concrete server class stops its worker thread in its own destructor, by calling its own
 * stop() explicitly. That way the worker never runs mainLoop() on a part of the object that has
 * already been destroyed. ~TCPServer only stops what TCPServer itself owns, without a virtual call.
 */


class TCPServer
{
public:
    explicit TCPServer(int port);
    virtual ~TCPServer();

    virtual void mainLoop() = 0;
    bool connected();
    virtual void stop();

    void setErrorMessageCallback(std::function<void(std::string)> callback);
    std::function<void(std::string)> getErrorMessageCallback();

    int getClientFd();
    int getPort();
    std::thread* getWorkerThread();

private:
    int port_;

    void start();
    void run();
    void serve();
    int openListeningSocket();
    void waitWhileRunning(std::chrono::milliseconds duration);

    int client_fd_ = -1;

    std::thread worker_;

    bool connected_ = false;

    std::function<void(std::string)> errorMessageCallback_ = [this](std::string msg)
    {
        write_all(client_fd_, msg);
        std::cerr << msg << std::endl;
    };


protected:
    std::atomic<bool> running_{false};

};

inline TCPServer::TCPServer(int port)
{
    port_ = port;
    client_fd_ = 0;
    start();
}

inline TCPServer::~TCPServer()
{
    TCPServer::stop();
}

inline std::thread* TCPServer::getWorkerThread()
{
    return &worker_;
}

inline void TCPServer::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) {
        return; // already running
    }

    worker_ = std::thread(&TCPServer::run, this);
}

inline void TCPServer::stop() {

    // Already stopped, for example by a derived class's destructor.
    if (!worker_.joinable()) {
        return;
    }

    running_ = false;

    std::cout << "Joining TCP server worker thread\n";
    worker_.join();
}

/*
 * The worker thread. Nothing escapes it: an error is logged, and after a short wait the
 * server starts listening again.
 */
inline void TCPServer::run() {

    std::cout << std::format("TCP server starting on port {}\n", port_);

    while (running_)
    {
        try
        {
            serve();
        }
        catch (const std::exception& e)
        {
            std::cerr << std::format("Port {}: server error: {}. Restarting\n", port_, e.what());
        }
        catch (...)
        {
            std::cerr << std::format("Port {}: unknown server error. Restarting\n", port_);
        }

        // Only waits after an error: when stopping, running_ is already false.
        waitWhileRunning(std::chrono::seconds(1));
    }

    std::cout << std::format("Server on port {} stopped\n", port_);
}


/*
 * Listen, then serve one client at a time until the server is stopped.
 */
inline void TCPServer::serve() {

    int server_fd = openListeningSocket();

    if (server_fd < 0) {
        return; // stopped before the port could be opened
    }

    // Close the listening socket however this function ends, so the port can be bound again.
    struct CloseOnExit
    {
        int fd;
        ~CloseOnExit() { close(fd); }
    } listening{server_fd};

    sockaddr_in client{};

    while (running_)
    {
        std::osyncstream(std::cout) << "TCP server listening on port " << port_ << std::endl;

        socklen_t client_len = sizeof(client);
        client_fd_ = accept(server_fd, (sockaddr*)&client, &client_len);

        if (client_fd_ < 0) {
            perror("accept");
            continue;
        }

        connected_ = true;
        std::cout << "Client Connected\n";

        // An error while serving this client ends its connection, not the server.
        try
        {
            mainLoop();
        }
        catch (const std::exception& e)
        {
            std::cerr << "Error: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error: unknown exception while serving a client" << std::endl;
        }

        std::cout << "Client Disconnected\n";
        connected_ = false;

        close(client_fd_);
    }
}


/*
 * Open a socket listening on port_. On failure, log it and try again every 2 s.
 * Returns -1 if the server is stopped first.
 */
inline int TCPServer::openListeningSocket() {

    while (running_)
    {
        const char* step = "socket";
        int fd = socket(AF_INET, SOCK_STREAM, 0);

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

        std::cerr << std::format("Port {}: {} failed ({}), retrying in 2 s\n", port_, step, std::strerror(error));

        waitWhileRunning(std::chrono::seconds(2));
    }

    return -1;
}


/*
 * Sleep for up to duration, returning early once the server is stopped.
 */
inline void TCPServer::waitWhileRunning(std::chrono::milliseconds duration) {

    const auto deadline = std::chrono::steady_clock::now() + duration;

    while (running_ && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

inline int TCPServer::getClientFd()
{
    return client_fd_;
}

inline int TCPServer::getPort()
{
    return port_;
}

inline void TCPServer::setErrorMessageCallback(std::function<void(std::string)> callback)
{
    errorMessageCallback_ = callback;
}

inline std::function<void(std::string)> TCPServer::getErrorMessageCallback()
{
    return errorMessageCallback_;
}

inline bool TCPServer::connected()
{
    return connected_;
}


/*
 * Control Server
 */


class ControlServer : public TCPServer
{
public:

    using TCPServer::TCPServer;
    ~ControlServer() override;

    void mainLoop() override;
    void setExposureCallback(std::function<std::string(int64_t)> callback);
    void setGainCallback(std::function<std::string(float)> callback);
    void setCaptureCallback(std::function<std::string(uint64_t)> callback);
    void setStatusCallback(std::function<std::string()> callback);
    void setResponseCallback(std::function<void(std::string)> callback);


private:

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
    TCPServer::stop();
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
    ssize_t n;

    while (running_) {
        struct pollfd pfd{};
        pfd.fd = getClientFd();
        pfd.events = POLLIN;

        int ret = poll(&pfd, 1, 100); // 100 ms timeout

        if (!running_)
            break;

        if (ret < 0) {
            if (errno == EINTR)
                continue;

            // Handle error
            break;
        }

        if (ret == 0)
            continue; // timeout; check running_ again

        if (pfd.revents & POLLIN) {
            n = read(getClientFd(), buffer, sizeof(buffer));

            if (n <= 0)
                break;

            int message_type = buffer[0];

            std::string response;

            switch (message_type)
            {
            case ControlMessageType::STATUS:
                response = replyFrom("STATUS", [&] { return statusCallback_(); });
                break;

            case ControlMessageType::CAPTURE:
                if (n==9)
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


    }

    std::cout << "ControlServer mainLoop exited" << std::endl;
}


/*
 * Send servers: a queue of items sent to the client by the worker thread
 */


template <class T>
class SendServer : public TCPServer
{
private:

    std::queue<T> dataQueue;
    std::mutex mtxSend_;
    std::condition_variable cvSend_;


public:
    SendServer(int port) : TCPServer(port) {};

    ~SendServer() override
    {
        SendServer::stop();
    }

    void send(T data)
    {
        dataQueue.push(data);
        cvSend_.notify_one();
    }

    virtual void sendFunction(T data) {}

    void mainLoop() override
    {

        while (running_)
        {
            {
                std::unique_lock<std::mutex> lock(mtxSend_);
                cvSend_.wait_for(lock, std::chrono::milliseconds(200));
            }

            if (!running_)
            {
                break;
            }

            while (!dataQueue.empty())
            {
                T request = dataQueue.front();
                dataQueue.pop();
                sendFunction(request);
            }
        }
    }


    void stop() override
    {
        std::thread* worker = getWorkerThread();

        // Already stopped, for example by a derived class's destructor.
        if (!worker->joinable()) {
            return;
        }

        std::cout << std::format("Stopping TCP Server on {}\n", getPort());

        running_ = false;
        cvSend_.notify_one();

        worker->join();
    }

};

class MessageServer : public SendServer<std::string>
{
public:
    MessageServer(int port) : SendServer(port) {};

    ~MessageServer() override
    {
        SendServer::stop();
    }

    void sendFunction(std::string data) override
    {
        try
        {
            write_all(getClientFd(), data);
        }
        catch (const std::runtime_error e)
        {
            std::cerr << e.what() << '\n';
        }
    }
};


#endif //SERVER_SERVERS_H
