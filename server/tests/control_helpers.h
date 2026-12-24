//
// Helpers for ControlServer tests: v1 command frames, and the replies the server hands to its
// response callback.
//

#ifndef SERVER_TESTS_CONTROL_HELPERS_H
#define SERVER_TESTS_CONTROL_HELPERS_H

#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "check.h"
#include "loopback.h"
#include "protocol.h"
#include "servers.h"


// Replies the server hands to its response callback, which runs on the server's thread.
class Replies
{
public:

    void push(const protocol::Message& reply)
    {
        {
            std::lock_guard lock(mutex_);
            replies_.push_back(reply);
        }

        ready_.notify_one();
    }

    protocol::Message next()
    {
        std::unique_lock lock(mutex_);

        if (!ready_.wait_for(lock, LOOPBACK_TIMEOUT, [this] { return !replies_.empty(); }))
            check::fail(__FILE__, __LINE__, "no reply from the control server");

        protocol::Message reply = replies_.front();
        replies_.pop_front();

        return reply;
    }

    // No reply arrives within the wait.
    bool none(std::chrono::milliseconds wait = std::chrono::milliseconds(300))
    {
        std::unique_lock lock(mutex_);

        return !ready_.wait_for(lock, wait, [this] { return !replies_.empty(); });
    }

    // Collect the server's replies.
    void attach(ControlServer& server)
    {
        server.setResponseCallback([this](const protocol::Message& reply) { push(reply); });
    }

private:

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<protocol::Message> replies_;
};


// A command frame: the header, then the payload.
inline std::string control_frame(uint8_t type, uint32_t request_id, const std::string& payload = "")
{
    const protocol::ControlHeader header{type, request_id, static_cast<uint32_t>(payload.size())};

    return protocol::bytesOf(header) + payload;
}


inline std::string control_frame(protocol::ControlType type, uint32_t request_id, const std::string& payload = "")
{
    return control_frame(static_cast<uint8_t>(type), request_id, payload);
}


inline std::string status_command(uint32_t request_id)
{
    return control_frame(protocol::ControlType::Status, request_id);
}


inline std::string capture_command(uint32_t request_id, uint64_t image_id)
{
    return control_frame(protocol::ControlType::Capture, request_id, protocol::bytesOf(image_id));
}


inline std::string exposure_command(uint32_t request_id, int64_t exposure)
{
    return control_frame(protocol::ControlType::SetExposure, request_id, protocol::bytesOf(exposure));
}


inline std::string gain_command(uint32_t request_id, float gain)
{
    return control_frame(protocol::ControlType::SetGain, request_id, protocol::bytesOf(gain));
}


// An OK or ERROR reply, as a number, for CHECK_EQ.
inline int status_of(const protocol::Message& reply)
{
    return static_cast<int>(reply.status);
}

constexpr int OK = static_cast<int>(protocol::MessageStatus::Ok);
constexpr int ERROR = static_cast<int>(protocol::MessageStatus::Error);


#endif //SERVER_TESTS_CONTROL_HELPERS_H
