//
// A SendServer of strings: the data port's connection handling, without the camera.
//

#ifndef SERVER_TESTS_STRING_SEND_SERVER_H
#define SERVER_TESTS_STRING_SEND_SERVER_H

#include <exception>
#include <iostream>
#include <string>

#include "servers.h"


class StringSendServer : public SendServer<std::string>
{
public:

    explicit StringSendServer(int port) : SendServer(port, false) {}

    ~StringSendServer() override
    {
        stop();
    }

protected:

    bool sendFunction(std::string item) override
    {
        try
        {
            write_all(getClientFd(), item);
            return true;
        }
        catch (const std::exception& e)
        {
            std::cerr << "Test send failed: " << e.what() << '\n';
            return false;
        }
    }
};


#endif //SERVER_TESTS_STRING_SEND_SERVER_H
