//
// ControlServer decodes each of today's four commands, calls the matching callback with the
// decoded value, and hands the callback's reply to the response callback. A callback that
// throws gives an error reply instead. A closed client is followed by the next one, and a new
// client replaces the current one.
//

#include <cstdint>
#include <stdexcept>
#include <string>

#include "check.h"
#include "control_helpers.h"
#include "loopback.h"
#include "servers.h"


TEST(control_server_decodes_status)
{
    Replies replies;
    bool called = false;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([&] { called = true; return std::string("status text"); });
    server.start();

    Client client;
    client.connect(server.getPort());
    client.send(status_command());

    CHECK_EQ(replies.next(), std::string("status text"));
    CHECK(called);
}


TEST(control_server_decodes_capture)
{
    Replies replies;
    uint64_t cookie = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setCaptureCallback([&](uint64_t value) { cookie = value; return std::string("captured"); });
    server.start();

    Client client;
    client.connect(server.getPort());
    client.send(command(ControlMessageType::CAPTURE, uint64_t{0x1122334455667788}));

    CHECK_EQ(replies.next(), std::string("captured"));
    CHECK_EQ(cookie, uint64_t{0x1122334455667788});
}


TEST(control_server_decodes_exposure)
{
    Replies replies;
    int64_t exposure = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setExposureCallback([&](int64_t value) { exposure = value; return std::string("exposure set"); });
    server.start();

    Client client;
    client.connect(server.getPort());
    client.send(command(ControlMessageType::SET_EXPOSURE, int64_t{20000}));

    CHECK_EQ(replies.next(), std::string("exposure set"));
    CHECK_EQ(exposure, int64_t{20000});
}


TEST(control_server_decodes_gain)
{
    Replies replies;
    float gain = 0.0f;

    ControlServer server(free_port());
    replies.attach(server);
    server.setGainCallback([&](float value) { gain = value; return std::string("gain set"); });
    server.start();

    Client client;
    client.connect(server.getPort());
    client.send(command(ControlMessageType::SET_GAIN, 2.5f));

    CHECK_EQ(replies.next(), std::string("gain set"));
    CHECK_EQ(gain, 2.5f);
}


TEST(control_server_callback_throws_gives_error_reply)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([]() -> std::string { throw std::runtime_error("camera fell over"); });
    server.setGainCallback([](float) { return std::string("gain set"); });
    server.start();

    Client client;
    client.connect(server.getPort());

    // The failing command gets an error reply naming the command and the reason.
    client.send(status_command());
    CHECK_EQ(replies.next(), std::string("ERROR: STATUS failed: camera fell over"));

    // The connection is still served afterwards.
    client.send(command(ControlMessageType::SET_GAIN, 1.0f));
    CHECK_EQ(replies.next(), std::string("gain set"));
}


TEST(control_server_accepts_next_client_after_one_closes)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client first;
    first.connect(server.getPort());
    first.send(status_command());
    CHECK_EQ(replies.next(), std::string("ok"));

    // The server notices the close and goes back to waiting.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    Client second;
    second.connect(server.getPort());
    second.send(status_command());
    CHECK_EQ(replies.next(), std::string("ok"));
}


TEST(control_server_second_client_replaces_first)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client first;
    first.connect(server.getPort());
    first.send(status_command());
    CHECK_EQ(replies.next(), std::string("ok"));

    // The new client takes over straight away, and the first is closed.
    Client second;
    second.connect(server.getPort());
    CHECK(first.wait_closed());

    second.send(status_command());
    CHECK_EQ(replies.next(), std::string("ok"));
}
