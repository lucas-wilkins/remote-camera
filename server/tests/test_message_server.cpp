//
// MessageServer, v1 (protocol.md §5): each client is greeted first, then every message goes to every
// client in the same order, framed with its header; a client disconnecting part way through a write,
// or one that stalls, is dropped without affecting the others; the same client_id reconnecting
// replaces its old connection; a 9th connection closes the oldest; a client that sends anything is
// dropped; and messages pushed from several threads all arrive.
//

#include <chrono>
#include <exception>
#include <format>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "loopback.h"
#include "protocol.h"
#include "servers.h"


using protocol::Message;
using protocol::MessageEvent;
using protocol::MessageStatus;
using protocol::Role;


namespace
{

const Message GREETING{0, 0, 0, 0, MessageStatus::Info, MessageEvent::CameraAvailable, "camera state"};


// An unprompted INFO message with this text.
Message info(std::string text)
{
    return Message{0, 0, 0, 0, MessageStatus::Info, MessageEvent::None, std::move(text)};
}


// Connect a client, read its greeting, and wait until the server has added it, so it receives every
// later message.
void connect_listener(Client& client, MessageServer& server, size_t expected_count, uint64_t client_id)
{
    client.connect_as(server.getPort(), Role::Message, client_id);
    CHECK_EQ(client.read_message().text, GREETING.text);
    CHECK(eventually([&] { return server.clientCount() == expected_count; }));
}


void start_with_greeting(MessageServer& server)
{
    server.setGreeting([] { return std::vector<protocol::Message>{GREETING}; });
    server.start();
}

}


TEST(message_server_greets_then_delivers_messages_with_all_fields)
{
    MessageServer server(free_port());
    start_with_greeting(server);

    Client client;
    client.connect_as(server.getPort(), Role::Message, 1);

    // The greeting comes first, as given.
    const Message greeting = client.read_message();

    CHECK_EQ(greeting.text, GREETING.text);
    CHECK_EQ(static_cast<int>(greeting.status), static_cast<int>(MessageStatus::Info));
    CHECK_EQ(static_cast<int>(greeting.event), static_cast<int>(MessageEvent::CameraAvailable));

    // Every header field arrives as sent.
    const Message sent{0x0123456789ABCDEF, 7, 0x1122334455667788, 0xA1A2A3A4A5A6A7A8,
                       MessageStatus::Ok, MessageEvent::None, "Capture requested"};

    server.send(sent);

    const Message received = client.read_message();

    CHECK_EQ(received.client_id, sent.client_id);
    CHECK_EQ(received.request_id, sent.request_id);
    CHECK_EQ(received.image_id, sent.image_id);
    CHECK_EQ(received.frame_seq, sent.frame_seq);
    CHECK_EQ(static_cast<int>(received.status), static_cast<int>(sent.status));
    CHECK_EQ(static_cast<int>(received.event), static_cast<int>(sent.event));
    CHECK_EQ(received.text, sent.text);
}


TEST(message_server_text_over_limit_is_cut)
{
    MessageServer server(free_port());
    start_with_greeting(server);

    Client client;
    connect_listener(client, server, 1, 1);

    server.send(info(std::string(protocol::MAX_MESSAGE_TEXT + 100, 'x')));

    CHECK_EQ(client.read_message().text, std::string(protocol::MAX_MESSAGE_TEXT, 'x'));
}


TEST(message_server_drops_client_disconnecting_mid_write)
{
    MessageServer server(free_port());
    start_with_greeting(server);

    Client client;
    connect_listener(client, server, 1, 1);

    // Far more than the socket buffers hold, so the server is still writing when the client goes.
    for (int i = 0; i < 900; i++)
        server.send(info(std::string(protocol::MAX_MESSAGE_TEXT, 'x')));

    CHECK_EQ(client.read_message().text, std::string(protocol::MAX_MESSAGE_TEXT, 'x'));

    client.close();

    // The client is dropped. Without MSG_NOSIGNAL a write to it would raise SIGPIPE and end this run.
    server.send(info("after the client left"));
    CHECK(eventually([&] { return server.clientCount() == 0; }));
}


TEST(message_server_clients_receive_every_message_in_order)
{
    MessageServer server(free_port());
    start_with_greeting(server);

    Client clients[3];
    for (size_t i = 0; i < 3; i++)
        connect_listener(clients[i], server, i + 1, i + 1);

    for (int i = 0; i < 100; i++)
        server.send(info(std::format("message {:03}", i)));

    for (Client& client : clients)
    {
        for (int i = 0; i < 100; i++)
            CHECK_EQ(client.read_message().text, std::format("message {:03}", i));
    }
}


TEST(message_server_drops_stalled_client_and_others_carry_on)
{
    // More messages than one client's queue may hold, on top of what its socket buffers take.
    constexpr int MESSAGES = 6000;

    MessageServer server(free_port());
    start_with_greeting(server);

    Client readers[2];
    Client stalled;

    connect_listener(readers[0], server, 1, 1);
    connect_listener(stalled, server, 2, 2);
    connect_listener(readers[1], server, 3, 3);

    // Each reader checks it gets every message, in order, while the stalled client reads nothing.
    bool complete[2] = {false, false};
    std::vector<std::thread> threads;

    for (int r = 0; r < 2; r++)
    {
        threads.emplace_back([&, r] {

            // A failed read throws; it must not escape the thread. complete stays false instead.
            try
            {
                for (int i = 0; i < MESSAGES; i++)
                {
                    const Message message = readers[r].read_message();

                    if (message.text.substr(0, 8) != std::format("{:08}", i))
                        return;
                }

                complete[r] = true;
            }
            catch (const std::exception&)
            {
            }
        });
    }

    // Paced, so the readers keep up while the stalled client's queue passes the limit.
    for (int i = 0; i < MESSAGES; i++)
    {
        std::string text = std::format("{:08}", i);
        text.resize(protocol::MAX_MESSAGE_TEXT, '.');

        server.send(info(std::move(text)));
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }

    for (std::thread& thread : threads)
        thread.join();

    CHECK(complete[0]);
    CHECK(complete[1]);
    CHECK_EQ(server.clientCount(), size_t{2});
}


TEST(message_server_same_client_id_replaces_its_old_connection)
{
    MessageServer server(free_port());
    start_with_greeting(server);

    Client other;
    Client old;

    connect_listener(other, server, 1, 1);
    connect_listener(old, server, 2, 2);

    // Client 2 reconnects: its old connection is closed, and the count stays at 2.
    Client renewed;
    renewed.connect_as(server.getPort(), Role::Message, 2);
    CHECK_EQ(renewed.read_message().text, GREETING.text);

    CHECK(old.wait_closed());
    CHECK_EQ(server.clientCount(), size_t{2});

    server.send(info("both"));
    CHECK_EQ(other.read_message().text, std::string("both"));
    CHECK_EQ(renewed.read_message().text, std::string("both"));
}


TEST(message_server_ninth_connection_closes_oldest)
{
    MessageServer server(free_port());
    start_with_greeting(server);

    std::vector<std::unique_ptr<Client>> clients;

    for (size_t i = 0; i < MessageServer::MAX_CLIENTS; i++)
    {
        clients.push_back(std::make_unique<Client>());
        connect_listener(*clients.back(), server, i + 1, i + 1);
    }

    // The 9th takes the oldest one's place.
    Client ninth;
    ninth.connect_as(server.getPort(), Role::Message, 100);
    CHECK_EQ(ninth.read_message().text, GREETING.text);

    CHECK(clients.front()->wait_closed());
    CHECK_EQ(server.clientCount(), MessageServer::MAX_CLIENTS);

    // The newest is among those still served.
    server.send(info("hi"));
    CHECK_EQ(ninth.read_message().text, std::string("hi"));
}


TEST(message_server_client_that_sends_is_dropped)
{
    ReportedProblems problems;

    MessageServer server(free_port());
    server.setProblemCallback(problems.callback());
    start_with_greeting(server);

    Client talker;
    Client listener;

    connect_listener(talker, server, 1, 1);
    connect_listener(listener, server, 2, 2);

    // Nothing may be sent on the message port after the handshake.
    talker.send("hello?");

    CHECK(talker.wait_closed());
    CHECK(eventually([&] { return server.clientCount() == 1; }));
    CHECK(problems.reported("protocol error"));

    server.send(info("still here"));
    CHECK_EQ(listener.read_message().text, std::string("still here"));
}


TEST(message_server_messages_from_several_threads_all_delivered)
{
    constexpr int THREADS = 4;
    constexpr int PER_THREAD = 200;

    MessageServer server(free_port());
    start_with_greeting(server);

    Client client;
    connect_listener(client, server, 1, 1);

    std::vector<std::thread> threads;

    for (int t = 0; t < THREADS; t++)
    {
        threads.emplace_back([&, t] {
            for (int n = 0; n < PER_THREAD; n++)
                server.send(info(std::format("t{}:{:04}", t, n)));
        });
    }

    for (std::thread& thread : threads)
        thread.join();

    // Every thread's messages arrive, each thread's in the order it sent them.
    int next[THREADS] = {};

    for (int i = 0; i < THREADS * PER_THREAD; i++)
    {
        const std::string text = client.read_message().text;

        const int t = text[1] - '0';
        CHECK(t >= 0 && t < THREADS);

        CHECK_EQ(text, std::format("t{}:{:04}", t, next[t]));
        next[t]++;
    }

    for (int t = 0; t < THREADS; t++)
        CHECK_EQ(next[t], PER_THREAD);
}
