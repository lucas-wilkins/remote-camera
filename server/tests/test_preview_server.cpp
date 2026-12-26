//
// PreviewServer (protocol.md §7): viewers get the newest frame, with its header; a new viewer starts with
// the next frame; a slow viewer skips to the newest; a stalled viewer is dropped and the others carry on;
// clear() stops anything new being sent; the same client_id replaces its old connection; a fifth viewer
// closes the oldest; a viewer that sends anything, or leaves mid-frame, is dropped.
//

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "loopback.h"
#include "preview_server.h"
#include "protocol.h"


using protocol::Role;


namespace
{

// A frame as a viewer receives it.
struct Received
{
    protocol::PreviewHeader header{};
    std::string body;
};


Received read_preview(Client& client)
{
    Received received;
    received.header = protocol::readStruct<protocol::PreviewHeader>(client.read_exactly(sizeof(protocol::PreviewHeader)));

    CHECK_EQ(received.header.magic, protocol::PREVIEW_MAGIC);
    CHECK(received.header.length <= protocol::MAX_PREVIEW_BYTES);

    received.body = client.read_exactly(received.header.length);

    return received;
}


PreviewFrameInfo frame_info(uint64_t seq)
{
    return PreviewFrameInfo{seq, 1734700000123456789, 25000, 8.0f, 640, 480};
}


// A body of `size` bytes whose first 8 hold the sequence number, so a viewer can tell frames apart.
std::vector<uint8_t> body(uint64_t seq, size_t size = 1000)
{
    std::vector<uint8_t> bytes(size, static_cast<uint8_t>(seq));
    std::memcpy(bytes.data(), &seq, sizeof(seq));

    return bytes;
}


void publish(PreviewServer& server, uint64_t seq, size_t size = 1000)
{
    const std::vector<uint8_t> bytes = body(seq, size);
    server.publish(frame_info(seq), bytes);
}


// The sequence numbers of every frame that arrives until none has for a while.
std::vector<uint64_t> read_until_quiet(Client& client)
{
    std::vector<uint64_t> seqs;

    while (client.readable(std::chrono::milliseconds(500)))
        seqs.push_back(read_preview(client).header.preview_seq);

    return seqs;
}


// Whether the numbers only go up.
bool increasing(const std::vector<uint64_t>& seqs)
{
    for (size_t i = 1; i < seqs.size(); i++)
    {
        if (seqs[i] <= seqs[i - 1])
            return false;
    }

    return true;
}


void connect_viewer(Client& client, PreviewServer& server, size_t expected_count, uint64_t client_id)
{
    client.connect_as(server.getPort(), Role::Preview, client_id);
    CHECK(eventually([&] { return server.clientCount() == expected_count; }));
}


// The largest frame allowed. A viewer that doesn't read fills its socket buffers with a few of these, and
// leaves the server part way through one.
constexpr size_t BIG = protocol::MAX_PREVIEW_BYTES;

}


TEST(preview_server_sends_the_frame_with_its_header)
{
    PreviewServer server(free_port());
    server.start();

    Client viewer;
    connect_viewer(viewer, server, 1, 1);

    publish(server, 42);

    const Received received = read_preview(viewer);

    CHECK_EQ(received.header.preview_seq, uint64_t{42});
    CHECK_EQ(received.header.timestamp, uint64_t{1734700000123456789});
    CHECK_EQ(received.header.exposure, int64_t{25000});
    CHECK(received.header.analogue_gain == 8.0f);
    CHECK_EQ(received.header.width, uint32_t{640});
    CHECK_EQ(received.header.height, uint32_t{480});
    CHECK_EQ(received.header.pixel_format, protocol::JPEG_FOURCC);
    CHECK_EQ(received.header.length, uint32_t{1000});

    const std::vector<uint8_t> expected = body(42);
    CHECK(received.body == std::string(expected.begin(), expected.end()));
}


TEST(preview_server_new_viewer_starts_with_the_next_frame)
{
    PreviewServer server(free_port());
    server.start();

    // Given before the viewer connects: never sent to it.
    publish(server, 1);

    Client viewer;
    connect_viewer(viewer, server, 1, 1);

    CHECK(!viewer.readable(std::chrono::milliseconds(300)));

    publish(server, 2);
    CHECK_EQ(read_preview(viewer).header.preview_seq, uint64_t{2});
}


TEST(preview_server_slow_viewer_skips_to_the_newest)
{
    PreviewServer server(free_port());
    server.start();

    Client viewer;
    connect_viewer(viewer, server, 1, 1);

    // The viewer reads nothing while 20 frames are given: once its socket buffers are full, the frame being
    // written waits, and the frames given meanwhile replace each other.
    for (uint64_t seq = 1; seq <= 20; seq++)
    {
        publish(server, seq, BIG);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // It gets the first few, whole and in order, then the newest, and not all 20.
    const std::vector<uint64_t> seqs = read_until_quiet(viewer);

    CHECK(!seqs.empty());
    CHECK_EQ(seqs.front(), uint64_t{1});
    CHECK_EQ(seqs.back(), uint64_t{20});
    CHECK(increasing(seqs));
    CHECK(seqs.size() < 20);
}


TEST(preview_server_drops_stalled_viewer_and_others_carry_on)
{
    PreviewServer server(free_port());
    server.start();

    Client reader;
    Client stalled;

    connect_viewer(reader, server, 1, 1);
    connect_viewer(stalled, server, 2, 2);

    // The reader reads every frame it is sent, in a thread; the stalled viewer reads nothing.
    std::atomic<bool> stop{false};
    std::atomic<int> frames{0};
    std::atomic<bool> failed{false};

    std::thread reading([&]
    {
        // A failed read throws; it must not escape the thread.
        try
        {
            uint64_t last = 0;

            while (!stop)
            {
                if (!reader.readable(std::chrono::milliseconds(100)))
                    continue;

                const Received received = read_preview(reader);

                if (received.header.preview_seq <= last)
                    failed = true;

                last = received.header.preview_seq;
                frames++;
            }
        }
        catch (const std::exception&)
        {
            failed = true;
        }
    });

    // Frames for longer than the send timeout, so the stalled viewer is dropped.
    const auto until = std::chrono::steady_clock::now() + PreviewServer::SEND_TIMEOUT + std::chrono::seconds(2);
    uint64_t seq = 0;

    while (std::chrono::steady_clock::now() < until)
    {
        publish(server, ++seq, BIG);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    CHECK(stalled.wait_closed());
    CHECK_EQ(server.clientCount(), size_t{1});

    stop = true;
    reading.join();

    CHECK(!failed);
    CHECK(frames > 10);
}


TEST(preview_server_clear_sends_nothing_new)
{
    PreviewServer server(free_port());
    server.start();

    Client viewer;
    connect_viewer(viewer, server, 1, 1);

    // The viewer reads nothing until its socket buffers are full and a frame is part written.
    for (uint64_t seq = 1; seq <= 5; seq++)
    {
        publish(server, seq, BIG);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // Frame 6 waits for the viewer, and is cleared before it can be sent.
    publish(server, 6, BIG);
    server.clear();

    // The frames already started are finished; frame 6 is never sent.
    const std::vector<uint64_t> seqs = read_until_quiet(viewer);

    CHECK(!seqs.empty());
    CHECK(increasing(seqs));
    CHECK(seqs.back() < 6);

    // A frame given after clear() is sent.
    publish(server, 7);
    CHECK_EQ(read_preview(viewer).header.preview_seq, uint64_t{7});
}


TEST(preview_server_every_viewer_gets_frames)
{
    PreviewServer server(free_port());
    server.start();

    Client viewers[3];

    for (size_t i = 0; i < 3; i++)
        connect_viewer(viewers[i], server, i + 1, i + 1);

    publish(server, 7);

    for (Client& viewer : viewers)
        CHECK_EQ(read_preview(viewer).header.preview_seq, uint64_t{7});
}


TEST(preview_server_same_client_id_replaces_its_old_connection)
{
    PreviewServer server(free_port());
    server.start();

    Client other;
    Client old;

    connect_viewer(other, server, 1, 1);
    connect_viewer(old, server, 2, 2);

    Client renewed;
    renewed.connect_as(server.getPort(), Role::Preview, 2);

    CHECK(old.wait_closed());
    CHECK(eventually([&] { return server.clientCount() == 2; }));

    publish(server, 5);
    CHECK_EQ(read_preview(other).header.preview_seq, uint64_t{5});
    CHECK_EQ(read_preview(renewed).header.preview_seq, uint64_t{5});
}


TEST(preview_server_fifth_viewer_closes_oldest)
{
    PreviewServer server(free_port());
    server.start();

    std::vector<std::unique_ptr<Client>> viewers;

    for (size_t i = 0; i < PreviewServer::MAX_CLIENTS; i++)
    {
        viewers.push_back(std::make_unique<Client>());
        connect_viewer(*viewers.back(), server, i + 1, i + 1);
    }

    Client fifth;
    fifth.connect_as(server.getPort(), Role::Preview, 100);

    CHECK(viewers.front()->wait_closed());
    CHECK(eventually([&] { return server.clientCount() == PreviewServer::MAX_CLIENTS; }));

    publish(server, 9);
    CHECK_EQ(read_preview(fifth).header.preview_seq, uint64_t{9});
}


TEST(preview_server_viewer_that_sends_is_dropped)
{
    ReportedProblems problems;

    PreviewServer server(free_port());
    server.setProblemCallback(problems.callback());
    server.start();

    Client talker;
    Client listener;

    connect_viewer(talker, server, 1, 1);
    connect_viewer(listener, server, 2, 2);

    talker.send("hello?");

    CHECK(talker.wait_closed());
    CHECK(eventually([&] { return server.clientCount() == 1; }));
    CHECK(problems.reported("protocol error"));

    publish(server, 3);
    CHECK_EQ(read_preview(listener).header.preview_seq, uint64_t{3});
}


TEST(preview_server_drops_viewer_leaving_mid_frame)
{
    PreviewServer server(free_port());
    server.start();

    Client viewer;
    connect_viewer(viewer, server, 1, 1);

    publish(server, 1, BIG);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    viewer.close();

    // Without MSG_NOSIGNAL a write to it would raise SIGPIPE and end this run.
    publish(server, 2, BIG);
    CHECK(eventually([&] { return server.clientCount() == 0; }));
}
