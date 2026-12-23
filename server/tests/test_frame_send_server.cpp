//
// FrameSendServer, the data port, v1 (protocol.md §6): frames go out one at a time, oldest first, each
// waiting for its acknowledgement; frames captured with no client wait for one; a frame cut off or not
// acknowledged is sent again, whole, to the next client; a new client replaces the current one; bytes
// out of turn are a protocol error; and a client that stops reading is dropped without leaving the
// worker stuck.
//

#include <chrono>
#include <string>
#include <thread>

#include "check.h"
#include "loopback.h"
#include "protocol.h"
#include "string_frame_server.h"


using protocol::Role;


namespace
{

const std::string ACK = protocol::bytesOf(protocol::DataAck{protocol::ACK_MAGIC});


// Read one frame of the given size, then acknowledge it.
std::string receive(Client& client, size_t size)
{
    std::string frame = client.read_exactly(size);
    client.send(ACK);

    return frame;
}

}


TEST(frame_server_sends_frames_in_order_one_per_ack)
{
    StringFrameServer server(free_port());
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Data);

    CHECK(server.push("one"));
    CHECK(server.push("two"));
    CHECK(server.push("three"));

    // Nothing after the first frame until it is acknowledged.
    CHECK_EQ(client.read_exactly(3), std::string("one"));
    CHECK(!client.readable(std::chrono::milliseconds(300)));

    client.send(ACK);
    CHECK_EQ(receive(client, 3), std::string("two"));
    CHECK_EQ(receive(client, 5), std::string("three"));

    // Each acknowledged frame's handle is back on the free list.
    CHECK(eventually([&] { return server.frames.counts().free == 4; }));
    CHECK(server.frames.empty());
}


TEST(frame_server_delivered_callback_runs_on_ack)
{
    std::vector<uint64_t> delivered;
    std::mutex mutex;

    StringFrameServer server(free_port());
    server.setDeliveredCallback([&](const StringFrameServer::Frame& frame)
    {
        std::lock_guard lock(mutex);
        delivered.push_back(frame.frame_seq);
    });
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Data);

    CHECK(server.push("one"));
    CHECK_EQ(client.read_exactly(3), std::string("one"));

    // Sent, but not yet acknowledged: not delivered.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    {
        std::lock_guard lock(mutex);
        CHECK(delivered.empty());
    }

    // The acknowledgement may arrive in pieces.
    client.send(ACK.substr(0, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    client.send(ACK.substr(1));

    CHECK(eventually([&] { std::lock_guard lock(mutex); return delivered.size() == 1; }));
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
    client.connect_as(server.getPort(), Role::Data);

    CHECK_EQ(receive(client, 3), std::string("one"));
    CHECK_EQ(receive(client, 3), std::string("two"));
    CHECK_EQ(receive(client, 5), std::string("three"));
}


TEST(frame_server_resends_frame_cut_off_by_a_disconnect)
{
    StringFrameServer server(free_port());
    server.start();

    // Far more than the socket buffers hold, so the client can close part way through.
    const std::string big(32 * 1024 * 1024, 'x');

    Client first;
    first.connect_as(server.getPort(), Role::Data);

    CHECK(server.push(big));
    CHECK(server.push("after"));

    CHECK_EQ(first.read_exactly(1000), std::string(1000, 'x'));

    // Closing with unread bytes resets the connection, so the server's write fails part way.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    // The cut-off frame is back to Ready, still at the front, marked as a resend.
    CHECK_EQ(server.frames.counts().ready, size_t{2});
    CHECK_EQ(server.frames.counts().inFlight, size_t{0});
    CHECK_EQ(server.frames.pending().front().attempt, uint16_t{1});

    // The next client gets the whole frame from its start, then the one behind it.
    Client second;
    second.connect_as(server.getPort(), Role::Data);

    CHECK(receive(second, big.size()) == big);
    CHECK_EQ(receive(second, 5), std::string("after"));
    CHECK(eventually([&] { return server.frames.empty(); }));
}


TEST(frame_server_resends_frame_not_acknowledged)
{
    StringFrameServer server(free_port());
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Data);

    CHECK(server.push("one"));

    // Received in full, but the client goes before acknowledging it.
    CHECK_EQ(first.read_exactly(3), std::string("one"));
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    Client second;
    second.connect_as(server.getPort(), Role::Data);

    CHECK_EQ(receive(second, 3), std::string("one"));
    CHECK(eventually([&] { return server.frames.empty(); }));
}


TEST(frame_server_ack_with_nothing_sent_is_a_protocol_error)
{
    ReportedProblems problems;

    StringFrameServer server(free_port());
    server.setProblemCallback(problems.callback());
    server.start();

    Client client;
    client.connect_as(server.getPort(), Role::Data);

    client.send(ACK);

    CHECK(client.wait_closed());
    CHECK(problems.reported("protocol error"));
}


TEST(frame_server_extra_ack_is_a_protocol_error_and_the_next_frame_is_resent)
{
    ReportedProblems problems;

    StringFrameServer server(free_port());
    server.setProblemCallback(problems.callback());
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Data);

    // One frame, acknowledged twice.
    CHECK(server.push("one"));
    CHECK_EQ(first.read_exactly(3), std::string("one"));
    first.send(ACK + ACK);

    CHECK(eventually([&] { return server.frames.empty(); }));
    CHECK(first.wait_closed());
    CHECK(problems.reported("protocol error"));

    // A later frame still goes to the next client.
    CHECK(server.push("two"));

    Client second;
    second.connect_as(server.getPort(), Role::Data);
    CHECK_EQ(receive(second, 3), std::string("two"));
}


TEST(frame_server_wrong_ack_magic_is_a_protocol_error)
{
    StringFrameServer server(free_port());
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Data);

    CHECK(server.push("one"));
    CHECK_EQ(first.read_exactly(3), std::string("one"));
    first.send("NACK");

    // Closed, and the frame was not released: it goes to the next client.
    CHECK(first.wait_closed());

    Client second;
    second.connect_as(server.getPort(), Role::Data);
    CHECK_EQ(receive(second, 3), std::string("one"));
}


TEST(frame_server_accepts_next_client_after_one_closes)
{
    StringFrameServer server(free_port());
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Data);

    CHECK(server.push("one"));
    CHECK_EQ(receive(first, 3), std::string("one"));

    // The server notices the close and goes back to waiting.
    first.close();
    CHECK(eventually([&] { return !server.connected(); }));

    // A frame captured with no client waits for the next one.
    CHECK(server.push("two"));

    Client second;
    second.connect_as(server.getPort(), Role::Data);
    CHECK_EQ(receive(second, 3), std::string("two"));
}


TEST(frame_server_second_client_replaces_first)
{
    StringFrameServer server(free_port());
    server.start();

    Client first;
    first.connect_as(server.getPort(), Role::Data, 1);

    CHECK(server.push("one"));
    CHECK_EQ(receive(first, 3), std::string("one"));

    // The new client takes over once its handshake is complete. The first is told who replaced it, then
    // closed.
    Client second;
    second.connect_as(server.getPort(), Role::Data, 2);
    CHECK_EQ(first.read_until_closed(), protocol::encodeGoodbye(protocol::GoodbyeReason::Replaced, 2));

    CHECK(server.push("two"));
    CHECK_EQ(receive(second, 3), std::string("two"));
}


TEST(frame_server_drops_client_that_stops_reading)
{
    StringFrameServer server(free_port());
    server.start();

    Client stalled;
    stalled.connect_as(server.getPort(), Role::Data);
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
    next.connect_as(server.getPort(), Role::Data);

    CHECK(receive(next, 64 * 1024 * 1024) == std::string(64 * 1024 * 1024, 'x'));
    CHECK_EQ(receive(next, 4), std::string("next"));
}
