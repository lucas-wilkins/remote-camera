//
// ControlServer, v1 (protocol.md §3, §4): the handshake; framed commands, however the bytes arrive;
// each command's checks and its callback; exactly one reply per command, with the client's IDs; errors
// that keep the connection, and protocol errors that end it; and newest-client-wins, only after a
// valid handshake.
//

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>

#include "check.h"
#include "control_helpers.h"
#include "loopback.h"
#include "protocol.h"
#include "servers.h"


using protocol::Role;

constexpr uint64_t CLIENT = 0x0123456789ABCDEF;


TEST(control_server_status_reply_carries_the_client_ids)
{
    Replies replies;
    bool called = false;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([&] { called = true; return std::string("status text"); });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control, CLIENT);
    client.send(status_command(10));

    const protocol::Message reply = replies.next();

    CHECK(called);
    CHECK_EQ(status_of(reply), OK);
    CHECK_EQ(reply.text, std::string("status text"));
    CHECK_EQ(reply.client_id, CLIENT);
    CHECK_EQ(reply.request_id, uint32_t{10});
    CHECK_EQ(reply.image_id, uint64_t{0});
    CHECK_EQ(reply.frame_seq, uint64_t{0});
    CHECK_EQ(static_cast<int>(reply.event), static_cast<int>(protocol::MessageEvent::None));
}


TEST(control_server_capture_reply_has_image_id_and_frame_seq)
{
    Replies replies;
    uint64_t received = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setCaptureCallback([&](uint64_t image_id)
    {
        received = image_id;
        return ControlServer::CaptureResult{true, "Capture requested", 0xA1A2A3A4A5A6A7A8};
    });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);
    client.send(capture_command(7, 0x1122334455667788));

    const protocol::Message reply = replies.next();

    CHECK_EQ(received, uint64_t{0x1122334455667788});
    CHECK_EQ(status_of(reply), OK);
    CHECK_EQ(reply.request_id, uint32_t{7});
    CHECK_EQ(reply.image_id, uint64_t{0x1122334455667788});
    CHECK_EQ(reply.frame_seq, uint64_t{0xA1A2A3A4A5A6A7A8});
}


TEST(control_server_refused_capture_is_an_error_with_no_frame)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setCaptureCallback([](uint64_t)
    {
        return ControlServer::CaptureResult{false, "Capture refused: all 2 camera buffers in use", 99};
    });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);
    client.send(capture_command(3, 0));

    const protocol::Message reply = replies.next();

    CHECK_EQ(status_of(reply), ERROR);
    CHECK_EQ(reply.text, std::string("Capture refused: all 2 camera buffers in use"));
    CHECK_EQ(reply.image_id, uint64_t{0});
    CHECK_EQ(reply.frame_seq, uint64_t{0});
}


TEST(control_server_exposure_is_checked_then_passed_on)
{
    Replies replies;
    int64_t exposure = 0;
    int calls = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setExposureCallback([&](int64_t value) { exposure = value; calls++; return std::string("exposure set"); });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);

    client.send(exposure_command(1, 20000));
    CHECK_EQ(status_of(replies.next()), OK);
    CHECK_EQ(exposure, int64_t{20000});

    // Out of range: refused, and the callback never sees it.
    client.send(exposure_command(2, 0));
    CHECK_EQ(status_of(replies.next()), ERROR);

    client.send(exposure_command(3, int64_t{2147483648}));
    CHECK_EQ(status_of(replies.next()), ERROR);

    CHECK_EQ(calls, 1);
}


TEST(control_server_gain_is_checked_then_passed_on)
{
    Replies replies;
    float gain = 0.0f;
    int calls = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setGainCallback([&](float value) { gain = value; calls++; return std::string("gain set"); });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);

    client.send(gain_command(1, 2.5f));
    CHECK_EQ(status_of(replies.next()), OK);
    CHECK_EQ(gain, 2.5f);

    // Not finite, zero, or negative: refused.
    for (const float bad : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()})
    {
        client.send(gain_command(2, bad));
        CHECK_EQ(status_of(replies.next()), ERROR);
    }

    CHECK_EQ(calls, 1);
}


TEST(control_server_preview_commands_run_their_callbacks)
{
    Replies replies;
    int starts = 0;
    int stops = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setPreviewStartCallback([&] { starts++; return std::string("Preview started"); });
    server.setPreviewStopCallback([&]() -> std::string { stops++; throw std::runtime_error("no camera"); });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control, CLIENT);

    client.send(control_frame(protocol::ControlType::PreviewStart, 1));
    const protocol::Message started = replies.next();

    CHECK_EQ(status_of(started), OK);
    CHECK_EQ(started.text, std::string("Preview started"));
    CHECK_EQ(started.request_id, uint32_t{1});

    // A callback that throws: an ERROR reply with its reason.
    client.send(control_frame(protocol::ControlType::PreviewStop, 2));
    const protocol::Message stopped = replies.next();

    CHECK_EQ(status_of(stopped), ERROR);
    CHECK_EQ(stopped.text, std::string("no camera"));

    // Neither takes a payload: refused without calling back.
    client.send(control_frame(protocol::ControlType::PreviewStart, 3, "x"));
    CHECK_EQ(status_of(replies.next()), ERROR);

    client.send(control_frame(protocol::ControlType::PreviewStop, 4, "x"));
    CHECK_EQ(status_of(replies.next()), ERROR);

    CHECK_EQ(starts, 1);
    CHECK_EQ(stops, 1);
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
    client.connect_as(server.getPort(), Role::Control);

    // The failing command gets an error reply with the reason.
    client.send(status_command(1));

    const protocol::Message reply = replies.next();
    CHECK_EQ(status_of(reply), ERROR);
    CHECK_EQ(reply.text, std::string("camera fell over"));

    // The connection is still served afterwards.
    client.send(gain_command(2, 1.0f));
    CHECK_EQ(replies.next().text, std::string("gain set"));
}


TEST(control_server_two_commands_in_one_send)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("status"); });
    server.setGainCallback([](float) { return std::string("gain set"); });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);
    client.send(status_command(1) + gain_command(2, 1.5f));

    CHECK_EQ(replies.next().request_id, uint32_t{1});
    CHECK_EQ(replies.next().request_id, uint32_t{2});
}


TEST(control_server_command_sent_byte_by_byte)
{
    Replies replies;
    uint64_t received = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setCaptureCallback([&](uint64_t image_id)
    {
        received = image_id;
        return ControlServer::CaptureResult{true, "ok", 1};
    });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);

    // Each byte arrives on its own; nothing is handled until the command is complete.
    const std::string command = capture_command(5, 0x1122334455667788);

    for (size_t i = 0; i < command.size(); i++)
    {
        client.send(command.substr(i, 1));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        if (i + 1 < command.size())
            CHECK(replies.none(std::chrono::milliseconds(0)));
    }

    CHECK_EQ(replies.next().request_id, uint32_t{5});
    CHECK_EQ(received, uint64_t{0x1122334455667788});
}


TEST(control_server_unknown_type_and_wrong_length_keep_the_connection)
{
    Replies replies;
    int statusCalls = 0;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([&] { statusCalls++; return std::string("status"); });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);

    // An unknown type: its payload is skipped and the reply is an error.
    client.send(control_frame(uint8_t{9}, 1, "abc"));

    const protocol::Message unknown = replies.next();
    CHECK_EQ(status_of(unknown), ERROR);
    CHECK_EQ(unknown.text, std::string("unknown command type 9"));

    // A known type with the wrong length: likewise.
    client.send(control_frame(protocol::ControlType::Status, 2, "x"));
    CHECK_EQ(status_of(replies.next()), ERROR);

    client.send(control_frame(protocol::ControlType::Capture, 3, "1234"));
    CHECK_EQ(status_of(replies.next()), ERROR);

    // The stream is still in step.
    client.send(status_command(4));

    const protocol::Message reply = replies.next();
    CHECK_EQ(status_of(reply), OK);
    CHECK_EQ(reply.request_id, uint32_t{4});
    CHECK_EQ(statusCalls, 1);
}


TEST(control_server_length_over_limit_ends_the_connection)
{
    Replies replies;
    ReportedProblems problems;

    ControlServer server(free_port());
    replies.attach(server);
    server.setProblemCallback(problems.callback());
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Control);

    const protocol::ControlHeader header{0, 1, protocol::MAX_CONTROL_PAYLOAD + 1};
    client.send(protocol::bytesOf(header));

    // Closed, with nothing sent back on this socket, no reply, and the problem reported.
    CHECK_EQ(client.read_until_closed(), std::string());
    CHECK(replies.none());
    CHECK(eventually([&] { return !server.connected(); }));
    CHECK(problems.reported("protocol error"));
}


TEST(control_server_accepts_next_client_after_one_closes)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Control, 1);
    first.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{1});

    // The server notices the close and goes back to waiting.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    Client second;
    second.connect_as(server.getPort(), Role::Control, 2);
    second.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{2});
}


TEST(control_server_second_client_replaces_first)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Control, 1);
    first.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{1});

    // The new client takes over once its handshake is complete. The first is told who replaced it,
    // then closed.
    Client second;
    second.connect_as(server.getPort(), Role::Control, 2);
    CHECK_EQ(first.read_until_closed(), protocol::encodeGoodbye(protocol::GoodbyeReason::Replaced, 2));

    second.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{2});
}


TEST(control_server_same_client_reconnecting_gets_no_goodbye)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client old_connection;
    old_connection.connect_as(server.getPort(), Role::Control, 7);

    // The same client_id again, as after a network blip: the old connection is closed without a Goodbye.
    Client reconnected;
    reconnected.connect_as(server.getPort(), Role::Control, 7);
    CHECK_EQ(old_connection.read_until_closed(), std::string());

    reconnected.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{7});
}


TEST(control_server_bad_hello_never_disturbs_the_current_client)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client current;
    current.connect_as(server.getPort(), Role::Control, 1);

    // Wrong magic: closed without an answer.
    Client stray;
    stray.connect(server.getPort());
    stray.send(std::string(sizeof(protocol::Hello), 'x'));
    CHECK_EQ(stray.read_until_closed(), std::string());

    // Wrong version: the server's Hello, so the client can see why, then closed.
    Client old;
    old.connect(server.getPort());

    protocol::Hello hello{protocol::HELLO_MAGIC, 2, static_cast<uint8_t>(Role::Control), 5};
    old.send(protocol::bytesOf(hello));

    CHECK_EQ(old.read_until_closed(), protocol::encodeHello(Role::Control, 5));

    // Wrong role (a data client on the control port): likewise.
    Client lost;
    lost.connect(server.getPort());
    lost.send(protocol::encodeHello(Role::Data, 6));
    CHECK_EQ(lost.read_until_closed(), protocol::encodeHello(Role::Control, 6));

    // The current client was never replaced.
    current.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{1});
}


TEST(control_server_hello_in_pieces_is_accepted)
{
    Replies replies;

    ControlServer server(free_port());
    replies.attach(server);
    server.setStatusCallback([] { return std::string("ok"); });
    server.start();

    Client client;
    client.connect(server.getPort());

    const std::string hello = protocol::encodeHello(Role::Control, 3);
    client.send(hello.substr(0, 4));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    client.send(hello.substr(4));

    CHECK_EQ(client.read_exactly(sizeof(protocol::Hello)), protocol::encodeHello(Role::Control, 3));

    client.send(status_command(1));
    CHECK_EQ(replies.next().client_id, uint64_t{3});
}


TEST(control_server_handshake_times_out)
{
    ControlServer server(free_port());
    server.start();

    // Connected, but never sends its Hello.
    Client silent;
    silent.connect(server.getPort());

    const auto started = std::chrono::steady_clock::now();
    CHECK_EQ(silent.read_until_closed(protocol::HANDSHAKE_TIMEOUT + std::chrono::seconds(2)), std::string());

    CHECK(std::chrono::steady_clock::now() - started >= protocol::HANDSHAKE_TIMEOUT - std::chrono::milliseconds(300));
    CHECK(!server.connected());
}
