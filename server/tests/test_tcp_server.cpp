//
// Behaviour common to every TCPServer: a port can be bound again straight after the server on it
// stops, and stop() returns quickly with no client connected.
//

#include <chrono>
#include <string>
#include <thread>

#include "check.h"
#include "loopback.h"
#include "protocol.h"
#include "servers.h"
#include "string_frame_server.h"


TEST(tcp_server_port_reused_straight_after_stop)
{
    const int port = free_port();
    Client first_client;

    {
        MessageServer first(port);
        first.start();

        first_client.connect_as(port, protocol::Role::Message);
        first_client.read_message();
        CHECK(eventually([&] { return first.clientCount() == 1; }));

        first.send(protocol::Message{.text = "first"});
        CHECK_EQ(first_client.read_message().text, std::string("first"));
    }

    // The first server closed its connection when it stopped, which leaves that connection in
    // TIME_WAIT on this port. Without SO_REUSEADDR the second server couldn't bind for about a minute.

    MessageServer second(port);
    second.start();

    Client second_client;
    second_client.connect_as(port, protocol::Role::Message);
    second_client.read_message();
    CHECK(eventually([&] { return second.clientCount() == 1; }));

    second.send(protocol::Message{.text = "second"});
    CHECK_EQ(second_client.read_message().text, std::string("second"));
}


namespace
{

// Start a server, give it time to start listening, and time how long stop() takes.
template <class Server>
std::chrono::milliseconds time_stop(Server& server)
{
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const auto started = std::chrono::steady_clock::now();
    server.stop();

    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
}

}


TEST(tcp_server_stop_without_client_is_quick)
{
    ControlServer control(free_port());
    StringFrameServer data(free_port());
    MessageServer messages(free_port());

    CHECK(time_stop(control) < std::chrono::seconds(1));
    CHECK(time_stop(data) < std::chrono::seconds(1));
    CHECK(time_stop(messages) < std::chrono::seconds(1));
}
