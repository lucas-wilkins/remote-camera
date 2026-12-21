//
// ControlServer decodes each of today's four commands, calls the matching callback with the
// decoded value, and hands the callback's reply to the response callback. A callback that
// throws gives an error reply instead.
//

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>

#include "check.h"
#include "loopback.h"
#include "servers.h"


namespace
{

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

}


TEST(control_server_decodes_status)
{
    Client client;
    Replies replies;
    bool called = false;

    Running<ControlServer> running(free_port());
    running.server.setResponseCallback([&](std::string reply) { replies.push(reply); });
    running.server.setStatusCallback([&] { called = true; return std::string("status text"); });

    client.connect(running.server.getPort());
    client.send(std::string(1, static_cast<char>(ControlMessageType::STATUS)));

    CHECK_EQ(replies.next(), std::string("status text"));
    CHECK(called);
}


TEST(control_server_decodes_capture)
{
    Client client;
    Replies replies;
    uint64_t cookie = 0;

    Running<ControlServer> running(free_port());
    running.server.setResponseCallback([&](std::string reply) { replies.push(reply); });
    running.server.setCaptureCallback([&](uint64_t value) { cookie = value; return std::string("captured"); });

    client.connect(running.server.getPort());
    client.send(command(ControlMessageType::CAPTURE, uint64_t{0x1122334455667788}));

    CHECK_EQ(replies.next(), std::string("captured"));
    CHECK_EQ(cookie, uint64_t{0x1122334455667788});
}


TEST(control_server_decodes_exposure)
{
    Client client;
    Replies replies;
    int64_t exposure = 0;

    Running<ControlServer> running(free_port());
    running.server.setResponseCallback([&](std::string reply) { replies.push(reply); });
    running.server.setExposureCallback([&](int64_t value) { exposure = value; return std::string("exposure set"); });

    client.connect(running.server.getPort());
    client.send(command(ControlMessageType::SET_EXPOSURE, int64_t{20000}));

    CHECK_EQ(replies.next(), std::string("exposure set"));
    CHECK_EQ(exposure, int64_t{20000});
}


TEST(control_server_decodes_gain)
{
    Client client;
    Replies replies;
    float gain = 0.0f;

    Running<ControlServer> running(free_port());
    running.server.setResponseCallback([&](std::string reply) { replies.push(reply); });
    running.server.setGainCallback([&](float value) { gain = value; return std::string("gain set"); });

    client.connect(running.server.getPort());
    client.send(command(ControlMessageType::SET_GAIN, 2.5f));

    CHECK_EQ(replies.next(), std::string("gain set"));
    CHECK_EQ(gain, 2.5f);
}


TEST(control_server_callback_throws_gives_error_reply)
{
    Client client;
    Replies replies;

    Running<ControlServer> running(free_port());
    running.server.setResponseCallback([&](std::string reply) { replies.push(reply); });
    running.server.setStatusCallback([]() -> std::string { throw std::runtime_error("camera fell over"); });
    running.server.setGainCallback([](float) { return std::string("gain set"); });

    client.connect(running.server.getPort());

    // The failing command gets an error reply naming the command and the reason.
    client.send(std::string(1, static_cast<char>(ControlMessageType::STATUS)));
    CHECK_EQ(replies.next(), std::string("ERROR: STATUS failed: camera fell over"));

    // The connection is still served afterwards.
    client.send(command(ControlMessageType::SET_GAIN, 1.0f));
    CHECK_EQ(replies.next(), std::string("gain set"));
}
