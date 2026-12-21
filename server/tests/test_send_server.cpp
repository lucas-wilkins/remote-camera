//
// SendServer, the data port's connection handling: a closed client is followed by the next one,
// a new client replaces the current one, and a client that stops reading is dropped after the
// send timeout without leaving the worker stuck.
//

#include <chrono>
#include <string>

#include "check.h"
#include "loopback.h"
#include "string_send_server.h"


TEST(send_server_accepts_next_client_after_one_closes)
{
    StringSendServer server(free_port());
    server.start();

    Client first;
    first.connect(server.getPort());

    server.send("one");
    CHECK_EQ(first.read_exactly(3), std::string("one"));

    // The server notices the close and goes back to waiting.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    // An item queued with no client waits for the next one.
    server.send("two");

    Client second;
    second.connect(server.getPort());
    CHECK_EQ(second.read_exactly(3), std::string("two"));
}


TEST(send_server_second_client_replaces_first)
{
    StringSendServer server(free_port());
    server.start();

    Client first;
    first.connect(server.getPort());

    server.send("one");
    CHECK_EQ(first.read_exactly(3), std::string("one"));

    // The new client takes over straight away, and the first is closed.
    Client second;
    second.connect(server.getPort());
    CHECK(first.wait_closed());

    server.send("two");
    CHECK_EQ(second.read_exactly(3), std::string("two"));
}


TEST(send_server_drops_client_that_stops_reading)
{
    StringSendServer server(free_port());
    server.start();

    Client stalled;
    stalled.connect(server.getPort());
    CHECK(eventually([&] { return server.connected(); }));

    // Far more than the socket buffers hold, and the client never reads, so the write blocks
    // until the send timeout. (Reading to check for the close would unblock it, so watch the server.)
    server.send(std::string(64 * 1024 * 1024, 'x'));

    // A blocked send() returns a partial count if it moved any bytes before the timeout, and only
    // fails once a whole timeout passes with none, so dropping takes two or three timeouts in practice.
    const auto limit = TCPServer::SEND_TIMEOUT * 4;
    CHECK(eventually([&] { return !server.connected(); }, limit));

    // The worker isn't stuck: the next client is served.
    Client next;
    next.connect(server.getPort());

    server.send("next");
    CHECK_EQ(next.read_exactly(4), std::string("next"));
}
