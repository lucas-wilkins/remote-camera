//
// MessageServer sends a queued string to its connected client, and survives the client
// disconnecting partway through a write.
//

#include <chrono>
#include <string>
#include <thread>

#include "check.h"
#include "loopback.h"
#include "servers.h"


TEST(message_server_delivers_string)
{
    Client client;

    Running<MessageServer> running(free_port());
    client.connect(running.server.getPort());

    running.server.send("hello");

    CHECK_EQ(client.read_exactly(5), std::string("hello"));
}


TEST(message_server_survives_client_disconnecting_mid_write)
{
    Client client;

    Running<MessageServer> running(free_port());
    client.connect(running.server.getPort());

    // Far more than the socket buffers hold, so the server is still writing when the client goes.
    running.server.send(std::string(64 * 1024 * 1024, 'x'));
    CHECK_EQ(client.read_exactly(1024), std::string(1024, 'x'));

    client.close();

    // The interrupted write fails, and so does a later one to the closed connection. Without
    // MSG_NOSIGNAL either would raise SIGPIPE and end this test run.
    running.server.send("after the client left");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Reaching here means the process survived. (Noticing the disconnect is S2's job.)
}
