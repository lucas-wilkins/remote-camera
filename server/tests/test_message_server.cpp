//
// MessageServer sends a queued string to its connected client.
//

#include <string>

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
