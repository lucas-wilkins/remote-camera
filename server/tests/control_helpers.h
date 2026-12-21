//
// Helpers for ControlServer tests: today's command bytes, and the replies the server hands to its
// response callback.
//

#ifndef SERVER_TESTS_CONTROL_HELPERS_H
#define SERVER_TESTS_CONTROL_HELPERS_H

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "check.h"
#include "loopback.h"
#include "servers.h"


// Replies the server hands to its response callback, which runs on the server's thread.
class Replies
{
public:

    void push(const std::string& reply)
    {
        {
            std::lock_guard lock(mutex_);
            replies_.push_back(reply);
        }

        ready_.notify_one();
    }

    std::string next()
    {
        std::unique_lock lock(mutex_);

        if (!ready_.wait_for(lock, LOOPBACK_TIMEOUT, [this] { return !replies_.empty(); }))
            check::fail(__FILE__, __LINE__, "no reply from the control server");

        std::string reply = replies_.front();
        replies_.pop_front();

        return reply;
    }

    // Collect the server's replies.
    void attach(ControlServer& server)
    {
        server.setResponseCallback([this](std::string reply) { push(reply); });
    }

private:

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::string> replies_;
};


// A command as today's client sends it: one type byte, then the value's raw bytes.
template <class T>
std::string command(ControlMessageType type, T value)
{
    std::string bytes(1 + sizeof(T), '\0');

    bytes[0] = static_cast<char>(type);
    std::memcpy(bytes.data() + 1, &value, sizeof(T));

    return bytes;
}


inline std::string status_command()
{
    return std::string(1, static_cast<char>(ControlMessageType::STATUS));
}


#endif //SERVER_TESTS_CONTROL_HELPERS_H
