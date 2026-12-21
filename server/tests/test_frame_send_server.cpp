//
// FrameSendServer, the data port: frames go out one at a time, oldest first; frames captured with no
// client wait for one; a frame cut off part way is sent again, whole, to the next client; a new client
// replaces the current one; and a client that stops reading is dropped without leaving the worker stuck.
//

#include <chrono>
#include <string>

#include "check.h"
#include "loopback.h"
#include "string_frame_server.h"


TEST(frame_server_sends_frames_in_order)
{
    StringFrameServer server(free_port());
    server.start();

    Client client;
    client.connect(server.getPort());

    CHECK(server.push("one"));
    CHECK(server.push("two"));
    CHECK(server.push("three"));

    CHECK_EQ(client.read_exactly(11), std::string("onetwothree"));

    // Each delivered frame's handle is back on the free list.
    CHECK(eventually([&] { return server.frames.counts().free == 4; }));
    CHECK(server.frames.empty());
}


TEST(frame_server_holds_frames_until_a_client_connects)
{
    StringFrameServer server(free_port());
    server.start();

    CHECK(server.push("one"));
    CHECK(server.push("two"));
    CHECK(server.push("three"));

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(server.frames.counts().ready, size_t{3});

    Client client;
    client.connect(server.getPort());

    CHECK_EQ(client.read_exactly(11), std::string("onetwothree"));
}


TEST(frame_server_resends_frame_cut_off_by_a_disconnect)
{
    StringFrameServer server(free_port());
    server.start();

    // Far more than the socket buffers hold, so the client can close part way through.
    const std::string big(32 * 1024 * 1024, 'x');

    Client first;
    first.connect(server.getPort());

    CHECK(server.push(big));
    CHECK(server.push("after"));

    CHECK_EQ(first.read_exactly(1000), std::string(1000, 'x'));

    // Closing with unread bytes resets the connection, so the server's write fails part way.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    // The cut-off frame is back to Ready, still at the front.
    CHECK_EQ(server.frames.counts().ready, size_t{2});
    CHECK_EQ(server.frames.counts().inFlight, size_t{0});

    // The next client gets the whole frame from its start, then the one behind it.
    Client second;
    second.connect(server.getPort());

    CHECK(second.read_exactly(big.size()) == big);
    CHECK_EQ(second.read_exactly(5), std::string("after"));
    CHECK(eventually([&] { return server.frames.empty(); }));
}


TEST(frame_server_accepts_next_client_after_one_closes)
{
    StringFrameServer server(free_port());
    server.start();

    Client first;
    first.connect(server.getPort());

    CHECK(server.push("one"));
    CHECK_EQ(first.read_exactly(3), std::string("one"));

    // The server notices the close and goes back to waiting.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    // A frame captured with no client waits for the next one.
    CHECK(server.push("two"));

    Client second;
    second.connect(server.getPort());
    CHECK_EQ(second.read_exactly(3), std::string("two"));
}


TEST(frame_server_second_client_replaces_first)
{
    StringFrameServer server(free_port());
    server.start();

    Client first;
    first.connect(server.getPort());

    CHECK(server.push("one"));
    CHECK_EQ(first.read_exactly(3), std::string("one"));

    // The new client takes over straight away, and the first is closed.
    Client second;
    second.connect(server.getPort());
    CHECK(first.wait_closed());

    CHECK(server.push("two"));
    CHECK_EQ(second.read_exactly(3), std::string("two"));
}


TEST(frame_server_drops_client_that_stops_reading)
{
    StringFrameServer server(free_port());
    server.start();

    Client stalled;
    stalled.connect(server.getPort());
    CHECK(eventually([&] { return server.connected(); }));

    // Far more than the socket buffers hold, and the client never reads, so the write blocks
    // until the send timeout. (Reading to check for the close would unblock it, so watch the server.)
    CHECK(server.push(std::string(64 * 1024 * 1024, 'x')));

    // A blocked send() returns a partial count if it moved any bytes before the timeout, and only
    // fails once a whole timeout passes with none, so dropping takes two or three timeouts in practice.
    const auto limit = TCPServer::SEND_TIMEOUT * 4;
    CHECK(eventually([&] { return !server.connected(); }, limit));

    // The worker isn't stuck, and the frame wasn't lost: the next client gets it, then the next frame.
    CHECK(server.push("next"));

    Client next;
    next.connect(server.getPort());

    CHECK(next.read_exactly(64 * 1024 * 1024) == std::string(64 * 1024 * 1024, 'x'));
    CHECK_EQ(next.read_exactly(4), std::string("next"));
}
