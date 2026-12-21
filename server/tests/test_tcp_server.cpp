//
// Behaviour common to every TCPServer: a port can be bound again straight after the server
// on it stops.
//

#include <string>

#include "check.h"
#include "loopback.h"
#include "servers.h"


TEST(tcp_server_port_reused_straight_after_stop)
{
    const int port = free_port();
    Client first_client;

    {
        Running<MessageServer> first(port);
        first_client.connect(port);

        first.server.send("first");
        CHECK_EQ(first_client.read_exactly(5), std::string("first"));
    }

    // The first server closed its connection when it stopped, which leaves that connection in
    // TIME_WAIT on this port. Without SO_REUSEADDR the second server couldn't bind for about a minute.

    Client second_client;

    Running<MessageServer> second(port);
    second_client.connect(port);

    second.server.send("second");
    CHECK_EQ(second_client.read_exactly(6), std::string("second"));
}
