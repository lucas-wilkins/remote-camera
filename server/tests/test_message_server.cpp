//
// MessageServer: every message goes to every client in the same order; a client disconnecting
// part way through a write, or one that stalls, is dropped without affecting the others; a 9th
// connection closes the oldest; and messages pushed from several threads all arrive.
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
#include "servers.h"


namespace
{

// Connect a client and wait until the server has added it, so it receives every later message.
void connect_listener(Client& client, MessageServer& server, size_t expected_count)
{
    client.connect(server.getPort());
    CHECK(eventually([&] { return server.clientCount() == expected_count; }));
}

}


TEST(message_server_delivers_string)
{
    MessageServer server(free_port());
    server.start();

    Client client;
    connect_listener(client, server, 1);

    server.send("hello");

    CHECK_EQ(client.read_exactly(5), std::string("hello"));
}


TEST(message_server_drops_client_disconnecting_mid_write)
{
    MessageServer server(free_port());
    server.start();

    Client client;
    connect_listener(client, server, 1);

    // Far more than the socket buffers hold, so the server is still writing when the client goes.
    server.send(std::string(64 * 1024 * 1024, 'x'));
    CHECK_EQ(client.read_exactly(1024), std::string(1024, 'x'));

    client.close();

    // The client is dropped. Without MSG_NOSIGNAL a write to it would raise SIGPIPE and end this run.
    server.send("after the client left");
    CHECK(eventually([&] { return server.clientCount() == 0; }));
}


TEST(message_server_clients_receive_every_message_in_order)
{
    MessageServer server(free_port());
    server.start();

    Client clients[3];
    for (size_t i = 0; i < 3; i++)
        connect_listener(clients[i], server, i + 1);

    std::string expected;

    for (int i = 0; i < 100; i++)
    {
        const std::string message = std::format("message {:03}\n", i);

        server.send(message);
        expected += message;
    }

    for (Client& client : clients)
        CHECK_EQ(client.read_exactly(expected.size()), expected);
}


TEST(message_server_drops_stalled_client_and_others_carry_on)
{
    constexpr int MESSAGES = 1500;
    constexpr size_t MESSAGE_SIZE = 64 * 1024;

    MessageServer server(free_port());
    server.start();

    Client readers[2];
    Client stalled;

    connect_listener(readers[0], server, 1);
    connect_listener(stalled, server, 2);
    connect_listener(readers[1], server, 3);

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
                    const std::string message = readers[r].read_exactly(MESSAGE_SIZE);

                    if (message.substr(0, 8) != std::format("{:08}", i))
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
        std::string message = std::format("{:08}", i);
        message.resize(MESSAGE_SIZE, '.');

        server.send(std::move(message));
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }

    for (std::thread& thread : threads)
        thread.join();

    CHECK(complete[0]);
    CHECK(complete[1]);
    CHECK_EQ(server.clientCount(), size_t{2});
}


TEST(message_server_ninth_connection_closes_oldest)
{
    MessageServer server(free_port());
    server.start();

    std::vector<std::unique_ptr<Client>> clients;

    for (size_t i = 0; i < MessageServer::MAX_CLIENTS; i++)
    {
        clients.push_back(std::make_unique<Client>());
        connect_listener(*clients.back(), server, i + 1);
    }

    // The 9th takes the oldest one's place.
    Client ninth;
    ninth.connect(server.getPort());

    CHECK(clients.front()->wait_closed());
    CHECK_EQ(server.clientCount(), MessageServer::MAX_CLIENTS);

    // The newest is among those still served.
    server.send("hi");
    CHECK_EQ(ninth.read_exactly(2), std::string("hi"));
}


TEST(message_server_messages_from_several_threads_all_delivered)
{
    constexpr int THREADS = 4;
    constexpr int PER_THREAD = 200;

    MessageServer server(free_port());
    server.start();

    Client client;
    connect_listener(client, server, 1);

    // Each message is 8 bytes: "t<thread>:<number>\n".
    std::vector<std::thread> threads;

    for (int t = 0; t < THREADS; t++)
    {
        threads.emplace_back([&, t] {
            for (int n = 0; n < PER_THREAD; n++)
                server.send(std::format("t{}:{:04}\n", t, n));
        });
    }

    for (std::thread& thread : threads)
        thread.join();

    const std::string received = client.read_exactly(THREADS * PER_THREAD * 8);

    // Every thread's messages arrive, each thread's in the order it sent them.
    int next[THREADS] = {};

    for (size_t at = 0; at < received.size(); at += 8)
    {
        const int t = received[at + 1] - '0';
        CHECK(t >= 0 && t < THREADS);

        CHECK_EQ(received.substr(at, 8), std::format("t{}:{:04}\n", t, next[t]));
        next[t]++;
    }

    for (int t = 0; t < THREADS; t++)
        CHECK_EQ(next[t], PER_THREAD);
}
